#!/usr/bin/env python3
"""Build a U-Boot legacy script image (.scr) without needing mkimage.

Usage: python a1/mkscript.py input.cmd output.scr
"""
import struct
import sys
import zlib

IH_MAGIC = 0x27051956
IH_OS_LINUX = 5
IH_ARCH_ARM = 2
IH_TYPE_SCRIPT = 6
IH_COMP_NONE = 0


def make_script_image(data: bytes, name: str = "ums") -> bytes:
    hdr = bytearray(64)
    struct.pack_into(">I", hdr, 0, IH_MAGIC)
    struct.pack_into(">I", hdr, 4, 0)  # hcrc placeholder
    struct.pack_into(">I", hdr, 8, 0)  # time
    struct.pack_into(">I", hdr, 12, len(data))
    struct.pack_into(">I", hdr, 16, 0)  # load
    struct.pack_into(">I", hdr, 20, 0)  # ep
    struct.pack_into(">I", hdr, 24, zlib.crc32(data) & 0xFFFFFFFF)
    hdr[28] = IH_OS_LINUX
    hdr[29] = IH_ARCH_ARM
    hdr[30] = IH_TYPE_SCRIPT
    hdr[31] = IH_COMP_NONE
    nb = name.encode("ascii")[:31]
    hdr[32:32 + len(nb)] = nb
    hcrc = zlib.crc32(bytes(hdr)) & 0xFFFFFFFF
    struct.pack_into(">I", hdr, 4, hcrc)
    return bytes(hdr) + data


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    data = open(src, "rb").read()
    if not data.endswith(b"\n"):
        data += b"\n"
    open(dst, "wb").write(make_script_image(data, src.rsplit("/", 1)[-1].split(".")[0][:31]))
    print(f"{dst}: {len(data)} bytes payload")
    return 0


if __name__ == "__main__":
    sys.exit(main())
