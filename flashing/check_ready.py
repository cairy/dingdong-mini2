#!/usr/bin/env python3
"""Verify that all local flashing prerequisites are ready (no device needed).

Run via flashing/0-check-ready.cmd so the vendor venv interpreter is used.
"""
from __future__ import annotations

import hashlib
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
VENDOR = ROOT / "vendor"
REPO = VENDOR / "mt8516-speaker-firmware"
BASELINE = REPO / "firmware" / "2018_baseline"
MTKCLIENT = VENDOR / "mtkclient"
PLATFORM_TOOLS = VENDOR / "platform-tools"
ZADIG = VENDOR / "zadig-2.9.exe"
BACKUPS = ROOT / "backups"

failures = 0


def ok(msg: str) -> None:
    print(f"[ OK ] {msg}")


def bad(msg: str) -> None:
    global failures
    failures += 1
    print(f"[FAIL] {msg}")


def warn(msg: str) -> None:
    print(f"[WARN] {msg}")


def check_baseline() -> None:
    manifest_path = BASELINE / "manifest.json"
    if not manifest_path.is_file():
        bad(f"missing baseline manifest: {manifest_path}")
        return
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    all_ok = True
    for name, meta in manifest["files"].items():
        p = BASELINE / name
        if not p.is_file():
            bad(f"missing baseline file: {name}")
            all_ok = False
            continue
        digest = hashlib.sha256(p.read_bytes()).hexdigest()
        if p.stat().st_size != meta["size"] or digest != meta["sha256"]:
            bad(f"baseline checksum/size mismatch: {name}")
            all_ok = False
    if all_ok:
        ok(f"baseline firmware files verified ({len(manifest['files'])} files, sha256 OK)")


def check_tools() -> None:
    adb = PLATFORM_TOOLS / "adb.exe"
    fastboot = PLATFORM_TOOLS / "fastboot.exe"
    for tool in (adb, fastboot):
        if not tool.is_file():
            bad(f"missing platform-tool: {tool}")
    if adb.is_file() and fastboot.is_file():
        try:
            adb_out = subprocess.run([str(adb), "version"], capture_output=True, text=True, timeout=15)
            fb_out = subprocess.run([str(fastboot), "--version"], capture_output=True, text=True, timeout=15)
            if adb_out.returncode == 0 and fb_out.returncode == 0:
                fb_first = fb_out.stdout.splitlines()[0] if fb_out.stdout else ""
                ok("adb / fastboot present: " + adb_out.stdout.splitlines()[0])
                fb_ver = fb_first.split("version", 1)[1].strip().split("-")[0] if "version" in fb_first else ""
                try:
                    fb_major = int(fb_ver.split(".")[0])
                except ValueError:
                    fb_major = None
                if fb_major is not None and fb_major >= 36:
                    bad(
                        f"fastboot {fb_ver} is too new: >=36 stalls at 'Fetching super' on this MTK "
                        "bootloader before writing anything. Replace vendor/platform-tools with r35.0.2: "
                        "https://dl.google.com/android/repository/platform-tools_r35.0.2-win.zip"
                    )
                else:
                    ok(f"fastboot version OK ({fb_ver or fb_first})")
            else:
                bad("adb / fastboot failed to run")
        except Exception as exc:  # noqa: BLE001
            bad(f"adb / fastboot check failed: {exc}")

    if ZADIG.is_file():
        ok(f"Zadig present: {ZADIG.name}")
    else:
        bad(f"missing Zadig: {ZADIG}")

    if (MTKCLIENT / "mtkclient").is_dir():
        ok("mtkclient source present")
    else:
        bad(f"missing mtkclient checkout: {MTKCLIENT / 'mtkclient'}")
    if (MTKCLIENT / "mtkclient" / "Windows" / "libusb-1.0.dll").is_file():
        ok("mtkclient Windows libusb DLL present")
    else:
        bad("missing mtkclient/Windows/libusb-1.0.dll")


def check_python_deps() -> None:
    modules = ["serial", "usb.core", "Crypto", "colorama", "capstone", "unicorn", "keystone"]
    missing = []
    for mod in modules:
        try:
            __import__(mod)
        except Exception as exc:  # noqa: BLE001
            missing.append(f"{mod} ({exc})")
    if missing:
        bad("missing Python modules in venv: " + ", ".join(missing))
    else:
        ok("Python modules present: pyserial, pyusb, pycryptodome, colorama, capstone, unicorn, keystone")

    if MTKCLIENT.is_dir():
        sys.path.insert(0, str(MTKCLIENT))
        try:
            from mtkclient.config.mtk_config import MtkConfig  # noqa: F401
            from mtkclient.Library.mtk_class import Mtk  # noqa: F401
            ok("mtkclient imports work (MtkConfig / Mtk)")
        except Exception as exc:  # noqa: BLE001
            bad(f"mtkclient import failed: {exc}")


def check_dirs() -> None:
    if BACKUPS.is_dir():
        ok(f"backup directory ready: {BACKUPS}")
    else:
        warn(f"backup directory does not exist yet (created automatically): {BACKUPS}")
    if (REPO / "dingdong_setup.py").is_file():
        ok("A-plan setup wizard present: dingdong_setup.py")
    else:
        bad(f"missing setup wizard: {REPO / 'dingdong_setup.py'}")


def main() -> int:
    print(f"Python: {sys.executable} ({sys.version.split()[0]})")
    check_tools()
    check_baseline()
    check_python_deps()
    check_dirs()
    print()
    if failures:
        print(f"NOT READY: {failures} check(s) failed.")
        return 1
    print("ALL READY. Next steps:")
    print("  1. Run flashing\\1-wait-brom.cmd, then hold [Vol+]+[Vol-] and plug in the DATA USB cable.")
    print("  2. Open Zadig as Administrator, install WinUSB for VID_0E8D&PID_0003.")
    print("  3. Run flashing\\1-wait-brom.cmd again to confirm WinUSB, then flashing\\2-flash-a-baseline.cmd.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
