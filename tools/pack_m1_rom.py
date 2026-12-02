#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Korg M1 4MB PCM Wave ROM Packer for zephyr_m1 (ESP32-S3-N16R8)

Merges the 8 x 512KB Korg M1 PCM EPROM dumps (IC36..IC43) into a single
4MB (4,194,304 bytes) raw 16-bit signed little-endian PCM binary image
ready to flash to the dedicated `m1_wave_rom` partition at 0x400000.

ROM pairing reference (mwedmark/fm1-m1 docs/M1_ROM.md):
  12-bit sample = (high_chip_byte << 8) | (low_chip_byte & 0xF0)
  Pairs in sequence:
    Bank 0 (first 1M samples): (IC40, IC36), (IC41, IC37)
    Bank 1 (next  1M samples): (IC42, IC38), (IC43, IC39)

Usage:
  python3 tools/pack_m1_rom.py /path/to/m1_roms/ -o m1_wave_rom.bin
"""

import argparse
import glob
import os
import struct
import sys

CHIP_SIZE = 512 * 1024  # 512 KB per ROM chip
PAIRS = [
    ("ic40", "ic36"),
    ("ic41", "ic37"),
    ("ic42", "ic38"),
    ("ic43", "ic39"),
]


def find_chip(rom_dir: str, tag: str) -> str:
    candidates = glob.glob(os.path.join(rom_dir, "*"))
    for path in candidates:
        if os.path.isfile(path) and tag in os.path.basename(path).lower():
            return path
    raise FileNotFoundError(f"Could not find ROM file matching '{tag}' in {rom_dir}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Pack Korg M1 PCM ROMs into 4MB int16 LE .bin")
    parser.add_argument("rom_dir", help="Directory containing IC36..IC43 512KB ROM dumps")
    parser.add_argument("-o", "--output", default="m1_wave_rom.bin", help="Output 4MB binary path")
    args = parser.parse_args()

    out = bytearray(4 * 1024 * 1024)
    out_off = 0

    for hi_tag, lo_tag in PAIRS:
        hi_path = find_chip(args.rom_dir, hi_tag)
        lo_path = find_chip(args.rom_dir, lo_tag)
        print(f"Merging pair ({os.path.basename(hi_path)}, {os.path.basename(lo_path)})...")

        with open(hi_path, "rb") as fh, open(lo_path, "rb") as fl:
            hi = fh.read()
            lo = fl.read()

        if len(hi) != CHIP_SIZE or len(lo) != CHIP_SIZE:
            print(f"ERROR: expected {CHIP_SIZE} bytes per chip, got {len(hi)} and {len(lo)}",
                  file=sys.stderr)
            return 1

        for i in range(CHIP_SIZE):
            # 16-bit signed LE: high byte in bits 15..8, low chip upper nibble in bits 7..4
            sample = (hi[i] << 8) | (lo[i] & 0xF0)
            struct.pack_into("<H", out, out_off, sample)
            out_off += 2

    with open(args.output, "wb") as fout:
        fout.write(out)

    print(f"\nSuccess! Wrote {len(out):,} bytes -> {args.output}")
    print("\nFlash once to ESP32-S3-N16R8 m1_wave_rom partition (0x400000):")
    print(f"  esptool.py --chip esp32s3 --port /dev/ttyACM0 --baud 921600 "
          f"write_flash 0x400000 {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
