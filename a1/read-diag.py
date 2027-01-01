#!/usr/bin/env python3
"""Read the text out of the A1 U-Boot diag UMS disk (must run as Administrator)."""
import ctypes
import ctypes.wintypes as wt
import os
import sys

k = ctypes.WinDLL("kernel32", use_last_error=True)
k.CreateFileW.argtypes = [wt.LPCWSTR, wt.DWORD, wt.DWORD, wt.LPVOID, wt.DWORD,
                          wt.DWORD, wt.HANDLE]
k.CreateFileW.restype = wt.HANDLE
k.ReadFile.argtypes = [wt.HANDLE, wt.LPVOID, wt.DWORD, ctypes.POINTER(wt.DWORD),
                       wt.LPVOID]
k.ReadFile.restype = wt.BOOL
k.CloseHandle.argtypes = [wt.HANDLE]


def main():
    disk = int(sys.argv[1]) if len(sys.argv) > 1 else 2
    path = rf"\\.\PhysicalDrive{disk}"
    h = k.CreateFileW(path, 0x80000000, 3, None, 3, 0, None)
    if not h or h == wt.HANDLE(-1).value:
        print(f"CreateFileW({path}) failed, err={ctypes.get_last_error()}"
              " (run as Administrator?)")
        return 1
    try:
        buf = ctypes.create_string_buffer(262144)
        nread = wt.DWORD(0)
        if not k.ReadFile(h, buf, 262144, ctypes.byref(nread), None):
            print(f"ReadFile failed, err={ctypes.get_last_error()}")
            return 1
    finally:
        k.CloseHandle(h)

    raw = buf.raw[:nread.value]
    end = len(raw)
    while end > 0 and raw[end - 1] == 0:
        end -= 1
    text = raw[:end].replace(b"\x00", b"").decode("ascii", "replace")
    out_dir = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out_path = os.path.join(out_dir, "backups", "a1-diag.txt")
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(text)
    print(text)
    print(f"--- saved to {out_path} ---")
    return 0


if __name__ == "__main__":
    sys.exit(main())
