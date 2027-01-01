#!/usr/bin/env python3
"""Read the A1 eMMC exposed by U-Boot UMS on Windows to a raw image file.

Must run as Administrator (raw physical disk access). Legal on this device
because the FEL U-Boot build reports the UMS disk as read-only.

Usage:
  python a1/emmc-backup.py --list
  python a1/emmc-backup.py --auto
  python a1/emmc-backup.py --disk 2 [--out-dir backups] [--skip-verify]
"""
import argparse
import ctypes
import ctypes.wintypes as wt
import hashlib
import json
import os
import subprocess
import sys
import time
from datetime import datetime

GENERIC_READ = 0x80000000
FILE_SHARE_READ = 0x00000001
FILE_SHARE_WRITE = 0x00000002
OPEN_EXISTING = 3
INVALID_HANDLE_VALUE = wt.HANDLE(-1).value
IOCTL_DISK_GET_LENGTH_INFO = 0x0007405C

kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.CreateFileW.argtypes = [
    wt.LPCWSTR, wt.DWORD, wt.DWORD, wt.LPVOID, wt.DWORD, wt.DWORD, wt.HANDLE,
]
kernel32.CreateFileW.restype = wt.HANDLE
kernel32.DeviceIoControl.argtypes = [
    wt.HANDLE, wt.DWORD, wt.LPVOID, wt.DWORD, wt.LPVOID, wt.DWORD,
    ctypes.POINTER(wt.DWORD), wt.LPVOID,
]
kernel32.DeviceIoControl.restype = wt.BOOL
kernel32.ReadFile.argtypes = [
    wt.HANDLE, wt.LPVOID, wt.DWORD, ctypes.POINTER(wt.DWORD), wt.LPVOID,
]
kernel32.ReadFile.restype = wt.BOOL
kernel32.CloseHandle.argtypes = [wt.HANDLE]
kernel32.CloseHandle.restype = wt.BOOL


def open_physical_disk(n: int) -> wt.HANDLE:
    path = f"\\\\.\\PhysicalDrive{n}"
    h = kernel32.CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             None, OPEN_EXISTING, 0, None)
    if h == INVALID_HANDLE_VALUE or not h:
        raise OSError(ctypes.get_last_error(),
                      f"CreateFileW({path}) failed (run as Administrator?)")
    return h


def disk_size(h: wt.HANDLE) -> int:
    out = ctypes.c_uint64(0)
    returned = wt.DWORD(0)
    ok = kernel32.DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, None, 0,
                                  ctypes.byref(out), ctypes.sizeof(out),
                                  ctypes.byref(returned), None)
    if not ok:
        raise OSError(ctypes.get_last_error(), "IOCTL_DISK_GET_LENGTH_INFO failed")
    return out.value


def read_exact(h: wt.HANDLE, size: int) -> bytes:
    buf = ctypes.create_string_buffer(size)
    nread = wt.DWORD(0)
    if not kernel32.ReadFile(h, buf, size, ctypes.byref(nread), None):
        raise OSError(ctypes.get_last_error(), "ReadFile failed")
    return buf.raw[:nread.value]


def get_disks():
    disks = {}
    try:
        ps = ("Get-Disk | Select-Object Number,FriendlyName,Model,Size,BusType,"
              "IsReadOnly,IsBoot,IsSystem,OperationalStatus | ConvertTo-Json -Depth 3")
        r = subprocess.run(["powershell", "-NoProfile", "-Command", ps],
                           capture_output=True, text=True, check=True)
        data = json.loads(r.stdout or "[]")
        for d in (data if isinstance(data, list) else [data]):
            disks[int(d["Number"])] = d
    except Exception:
        pass
    # Storage WMI can hide removable UMS devices; Win32_DiskDrive still lists them.
    ps2 = ("$b = (Get-Partition -DriveLetter C -ErrorAction SilentlyContinue | "
           "Select-Object -First 1).DiskNumber; "
           "Get-CimInstance Win32_DiskDrive | ForEach-Object { "
           "[pscustomobject]@{ Number = [int]$_.Index; FriendlyName = $_.Model; "
           "Model = $_.Model; Size = [uint64]$_.Size; "
           "BusType = $(if ($_.InterfaceType -eq 'USB') { 'USB' } else { $_.InterfaceType }); "
           "IsReadOnly = $false; IsBoot = ([int]$_.Index -eq [int]$b); "
           "IsSystem = ([int]$_.Index -eq [int]$b); OperationalStatus = $_.Status } } | "
           "ConvertTo-Json -Depth 3")
    r = subprocess.run(["powershell", "-NoProfile", "-Command", ps2],
                       capture_output=True, text=True, check=True)
    data = json.loads(r.stdout or "[]")
    for d in (data if isinstance(data, list) else [data]):
        n = int(d["Number"])
        if n not in disks:
            disks[n] = d
    return [disks[k] for k in sorted(disks)]


def show_disks(disks):
    print(f"{'Disk':>4}  {'Size':>12}  {'Bus':>4}  {'RO':>3}  {'Boot':>4}  {'Sys':>3}  FriendlyName")
    for d in disks:
        gb = d["Size"] / (1 << 30)
        print(f"{d['Number']:>4}  {gb:>9.2f} GiB  {str(d['BusType']):>4}  "
              f"{'yes' if d['IsReadOnly'] else 'no':>3}  "
              f"{'yes' if d['IsBoot'] else 'no':>4}  "
              f"{'yes' if d['IsSystem'] else 'no':>3}  {d.get('FriendlyName') or d.get('Model')}")


def pick_auto(disks):
    cands = [d for d in disks
             if str(d.get("BusType")) in ("USB", "7") and not d["IsSystem"] and not d["IsBoot"]
             and 3.0 * (1 << 30) <= d["Size"] <= 4.8 * (1 << 30)]
    if len(cands) == 1:
        return cands[0]
    print("Auto-pick failed (needs exactly one USB disk of 3.0-4.8 GiB).")
    print("Candidates:", [d["Number"] for d in cands])
    print("Run with --disk <N> after checking the list above.")
    return None


def copy_disk(disk_no: int, out_path: str, skip_verify: bool):
    h = open_physical_disk(disk_no)
    try:
        size = disk_size(h)
        print(f"Disk {disk_no}: {size} bytes ({size / (1 << 30):.2f} GiB, "
              f"{size // 512} sectors)")
        if size == 0 or size % 512 != 0:
            raise RuntimeError(f"unexpected disk size: {size}")

        chunk = 4 << 20
        zeros = bytes(chunk)
        ones = b"\xff" * chunk
        filler = b"\xcc" * chunk
        filler_count = 0
        hsh = hashlib.sha256()
        t0 = time.time()
        written = 0
        print(f"Writing {out_path}")
        with open(out_path, "wb") as f:
            while written < size:
                want = min(chunk, size - written)
                data = read_exact(h, want)
                if not data:
                    raise RuntimeError(f"short read at {written}")
                if len(data) != want:
                    data += read_exact(h, want - len(data))
                f.write(data)
                hsh.update(data)
                if data == zeros[:len(data)] or data == ones[:len(data)] or data == filler[:len(data)]:
                    filler_count += len(data)
                written += len(data)
                if written % (256 << 20) < want or written == size:
                    dt = max(time.time() - t0, 1e-6)
                    print(f"  {written / (1 << 30):.2f}/{size / (1 << 30):.2f} GiB "
                          f"({written * 100 / size:.1f}%) {written / dt / (1 << 20):.1f} MiB/s",
                          flush=True)
            f.flush()
            os.fsync(f.fileno())
        elapsed = time.time() - t0
        print(f"Read done: {written} bytes in {elapsed:.1f}s "
              f"({written / elapsed / (1 << 20):.1f} MiB/s), sha256={hsh.hexdigest()}")
        if filler_count > size * 0.5:
            raise RuntimeError(f"suspicious: {filler_count} filler bytes read")
    finally:
        kernel32.CloseHandle(h)

    if not skip_verify:
        print("Verifying by re-reading disk and comparing with image...")
        h = open_physical_disk(disk_no)
        t0 = time.time()
        checked = 0
        try:
            with open(out_path, "rb") as f:
                while checked < size:
                    want = min(chunk, size - checked)
                    disk_data = read_exact(h, want)
                    if len(disk_data) != want:
                        disk_data += read_exact(h, want - len(disk_data))
                    file_data = f.read(want)
                    if disk_data != file_data:
                        pos = next(i for i, (a, b) in enumerate(zip(disk_data, file_data)) if a != b)
                        raise RuntimeError(f"verify mismatch at byte {checked + pos}")
                    checked += want
                    if checked % (512 << 20) < want or checked == size:
                        print(f"  verified {checked / (1 << 30):.2f}/{size / (1 << 30):.2f} GiB",
                              flush=True)
        finally:
            kernel32.CloseHandle(h)
        print(f"Verify OK in {time.time() - t0:.1f}s")

    return size, hsh.hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--auto", action="store_true")
    ap.add_argument("--disk", type=int)
    ap.add_argument("--out-dir", default=os.path.join(os.path.dirname(os.path.dirname(
        os.path.abspath(__file__))), "backups"))
    ap.add_argument("--skip-verify", action="store_true")
    args = ap.parse_args()

    disks = get_disks()
    if args.list:
        show_disks(disks)
        return

    if args.disk is None:
        if not args.auto:
            show_disks(disks)
            print("Specify --disk N or --auto")
            return
        d = pick_auto(disks)
        if d is None:
            return 1
        args.disk = d["Number"]
    else:
        d = next((x for x in disks if x["Number"] == args.disk), None)
        if d is None:
            print(f"Disk {args.disk} not found")
            return 1

    if d["IsSystem"] or d["IsBoot"]:
        print(f"Refusing to read system/boot disk {args.disk}")
        return 1

    show_disks(disks)
    stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
    out_dir = os.path.join(args.out_dir, f"a1-{stamp}")
    os.makedirs(out_dir, exist_ok=True)
    img_path = os.path.join(out_dir, "emmc-full.img")
    size, sha = copy_disk(args.disk, img_path, args.skip_verify)
    meta = {
        "timestamp": stamp,
        "disk_number": args.disk,
        "disk_name": d.get("FriendlyName") or d.get("Model"),
        "size_bytes": size,
        "sha256": sha,
        "image": os.path.abspath(img_path),
    }
    with open(os.path.join(out_dir, "backup.json"), "w", encoding="utf-8") as f:
        json.dump(meta, f, ensure_ascii=False, indent=2)
    print(f"Saved: {img_path}")
    print(f"SHA256: {sha}")
    print(f"Metadata: {os.path.join(out_dir, 'backup.json')}")


if __name__ == "__main__":
    sys.exit(main() or 0)
