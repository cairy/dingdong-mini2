#!/usr/bin/env python3
"""Quick sanity check of an A1 eMMC raw image: MBR/GPT partitions, Allwinner
eGON boot0 header, and SHA256."""
import hashlib
import struct
import sys


def guid(b: bytes) -> str:
    a, b1, c = struct.unpack("<IHH", b[:8])
    return f"{a:08x}-{b1:04x}-{c:04x}-{b[8:10].hex()}-{b[10:16].hex()}"


def main(path):
    with open(path, "rb") as f:
        data = f.read()

    size = len(data)
    print(f"file: {path}")
    print(f"size: {size} bytes ({size / (1 << 30):.2f} GiB, {size // 512} sectors)")
    print(f"sha256: {hashlib.sha256(data).hexdigest()}")

    mbr = data[:512]
    print(f"MBR signature: {mbr[510:512].hex()} "
          f"({'ok' if mbr[510:512] == b'\x55\xaa' else 'MISSING/not MBR'})")
    for i in range(4):
        e = mbr[446 + i * 16: 446 + (i + 1) * 16]
        ptype = e[4]
        if ptype:
            start = struct.unpack("<I", e[8:12])[0]
            count = struct.unpack("<I", e[12:16])[0]
            print(f"  MBR part{i + 1}: type=0x{ptype:02x} start={start} sectors={count}")

    if data[512:520] == b"EFI PART":
        hdr = data[512:512 + 92]
        part_lba = struct.unpack("<Q", hdr[72:80])[0]
        num = struct.unpack("<I", hdr[80:84])[0]
        entsz = struct.unpack("<I", hdr[84:88])[0]
        print(f"GPT header: entries LBA {part_lba}, count {num}, entry size {entsz}")
        base = part_lba * 512
        for i in range(num):
            e = data[base + i * entsz: base + (i + 1) * entsz]
            if len(e) < 128 or e[:16] == b"\x00" * 16:
                continue
            first, last = struct.unpack("<QQ", e[32:48])
            name = e[56:128].decode("utf-16le", "ignore").split("\x00")[0]
            print(f"  GPT part{i + 1}: {name!r} type={guid(e[:16])} "
                  f"sectors {first}..{last} ({(last - first + 1) * 512 / (1 << 20):.1f} MiB)")
    else:
        print("No GPT header at LBA1")

    for off in (0x4000, 0x8000, 0x10000, 0x20000):
        if off + 8 <= size:
            magic = data[off:off + 8]
            if b"eGON" in magic or magic[:1] != b"\x00":
                print(f"offset {off:#x}: {magic!r}")

    egon = data.find(b"eGON.BT0", 0, 1 << 20)
    egon1 = data.find(b"eGON.BT1", 0, 1 << 20)
    print(f"eGON.BT0 offset: {egon:#x}" if egon >= 0 else "eGON.BT0 not found in first 1 MiB")
    print(f"eGON.BT1 offset: {egon1:#x}" if egon1 >= 0 else "eGON.BT1 not found in first 1 MiB")


if __name__ == "__main__":
    main(sys.argv[1])
