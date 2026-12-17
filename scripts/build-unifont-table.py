#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
"""Convert a GNU Unifont .hex (or .hex.gz) file into the flat BMP bitmap table
consumed by m23xq-term (/usr/share/m23xq-term/unifont_bmp.bin).

Binary format (2,162,688 bytes total):
  - Bytes [0 .. 65535]:          width per BMP codepoint (0=missing, 1=8x16, 2=16x16)
  - Bytes [65536 .. 2162687]:    32-byte glyph slot per BMP codepoint
                                 (8x16 uses first 16 bytes; 16x16 uses all 32 bytes)

Example (using Debian/Ubuntu 'unifont-bin' or upstream GNU Unifont .hex.gz):
  python3 scripts/build-unifont-table.py /usr/share/unifont/unifont.hex out/arm64-stage/unifont_bmp.bin
"""

import gzip
import os
import sys


def open_text(path: str):
    if path.endswith(".gz"):
        return gzip.open(path, "rt", encoding="ascii", errors="ignore")
    return open(path, "rt", encoding="ascii", errors="ignore")


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write(f"Usage: {sys.argv[0]} <unifont.hex[.gz]> <out/unifont_bmp.bin>\n")
        return 2

    src_path, dst_path = sys.argv[1], sys.argv[2]
    widths = bytearray(65536)
    glyphs = bytearray(65536 * 32)
    count = 0

    with open_text(src_path) as f:
        for line in f:
            line = line.strip()
            if ":" not in line:
                continue
            cp_hex, bmp_hex = line.split(":", 1)
            try:
                cp = int(cp_hex, 16)
            except ValueError:
                continue
            if cp < 0 or cp >= 0x10000:
                continue
            if len(bmp_hex) == 32:
                raw = bytes.fromhex(bmp_hex)
                widths[cp] = 1
                glyphs[cp * 32 : cp * 32 + 16] = raw
                count += 1
            elif len(bmp_hex) == 64:
                raw = bytes.fromhex(bmp_hex)
                widths[cp] = 2
                glyphs[cp * 32 : cp * 32 + 32] = raw
                count += 1

    if count == 0:
        sys.stderr.write(f"ERROR: No valid BMP glyphs parsed from {src_path}\n")
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(dst_path)), exist_ok=True)
    tmp_path = dst_path + ".tmp"
    with open(tmp_path, "wb") as out:
        out.write(widths)
        out.write(glyphs)
    os.replace(tmp_path, dst_path)
    print(f"Wrote {dst_path} ({len(widths) + len(glyphs)} bytes, {count} BMP glyphs)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
