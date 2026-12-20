#!/usr/bin/env python3
"""Copy the non-glibc shared libraries required by the given ELF binaries.

Walks DT_NEEDED transitively (via the cross readelf), resolves sonames in the
Yocto SDK sysroot and our local staging prefix, and copies them into --out.
glibc core libraries are expected on the device and are not bundled.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

# Core glibc libraries that must come from the device rootfs.
GLIBC_SKIP = {
    "ld-linux-aarch64.so.1",
    "libc.so.6",
    "libm.so.6",
    "libpthread.so.0",
    "libdl.so.2",
    "librt.so.1",
    "libresolv.so.2",
    "libutil.so.1",
    "libanl.so.1",
    "libnsl.so.1",
    "libBrokenLocale.so.1",
    "libthread_db.so.1",
}


def needed_libs(readelf, path):
    res = subprocess.run([readelf, "-d", path], capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"readelf failed on {path}:\n{res.stderr.strip()}")
    return re.findall(r"\(NEEDED\)\s+Shared library: \[([^\]]+)\]", res.stdout)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--readelf", required=True, help="cross readelf binary")
    ap.add_argument("--sysroot", required=True, help="Yocto target sysroot")
    ap.add_argument("--local-lib", required=True, help="staging lib dir (/usr/local/lib)")
    ap.add_argument("--out", required=True, help="bundle lib dir")
    ap.add_argument("binaries", nargs="+")
    args = ap.parse_args()

    search_dirs = [
        args.local_lib,
        os.path.join(args.sysroot, "usr/lib64"),
        os.path.join(args.sysroot, "lib64"),
        os.path.join(args.sysroot, "usr/lib"),
        os.path.join(args.sysroot, "lib"),
    ]
    os.makedirs(args.out, exist_ok=True)

    copied = {}
    unresolved = []
    queue = list(args.binaries)

    while queue:
        current = queue.pop(0)
        try:
            deps = needed_libs(args.readelf, current)
        except RuntimeError as exc:
            print(exc, file=sys.stderr)
            return 1
        for soname in deps:
            if soname in GLIBC_SKIP or soname in copied:
                continue
            src = None
            for d in search_dirs:
                cand = os.path.join(d, soname)
                if os.path.exists(cand):
                    src = cand
                    break
            if src is None:
                item = (os.path.basename(current), soname)
                if item not in unresolved:
                    unresolved.append(item)
                continue
            dst = os.path.join(args.out, soname)
            real = os.path.realpath(src)
            shutil.copyfile(real, dst)
            os.chmod(dst, 0o755)
            copied[soname] = real
            queue.append(dst)

    total = 0
    print(f"Bundled {len(copied)} shared libraries:")
    for soname in sorted(copied):
        size = os.path.getsize(os.path.join(args.out, soname))
        total += size
        print(f"  {soname:32s} {size / 1024:8.1f} KiB  <- {copied[soname]}")
    print(f"Total bundled library size: {total / 1024 / 1024:.2f} MiB")

    if unresolved:
        print("\nERROR: unresolved shared library dependencies:", file=sys.stderr)
        for binary, soname in unresolved:
            print(f"  {binary} needs {soname}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
