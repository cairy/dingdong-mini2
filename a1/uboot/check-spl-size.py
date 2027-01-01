#!/usr/bin/env python3
"""Fail if the sunxi SPL in a u-boot-sunxi-with-spl.bin gets too close to the
early stack/global-data area (0x5f20) in A33/R16 SRAM."""
import sys

data = open(sys.argv[1], "rb").read()
spl = data[:0x6000]
end = max(i for i, b in enumerate(spl) if b) + 1
print(f"SPL code ends at {end:#04x}, image size {len(data)}")
if end > 0x5e00:
    sys.exit("STOP: SPL too close to stack/global-data area")
