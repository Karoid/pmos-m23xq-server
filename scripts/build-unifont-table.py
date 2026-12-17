#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
"""Convert a GNU Unifont .hex (or .hex.gz) file into the M23U BMP bitmap table
consumed by m23xq-term (/usr/share/m23xq-term/unifont_bmp.bin).

Binary format (2,162,696 bytes total):
  - Bytes [0 .. 7]:              8-byte header ("M23U" + version=1 + 3 zero bytes)
  - Bytes [8 .. 65543]:          width per BMP codepoint (0=missing, 1=8x16, 2=16x16)
  - Bytes [65544 .. 2162695]:    32-byte glyph slot per BMP codepoint
                                 (8x16 uses first 16 bytes; 16x16 uses all 32 bytes)

Example (using Debian/Ubuntu 'unifont' package or upstream GNU Unifont .hex.gz):
  python3 scripts/build-unifont-table.py /usr/share/unifont/unifont.hex out/arm64-stage/unifont_bmp.bin
"""

import gzip
import os
import sys
import tempfile

M23U_HEADER = b"M23U\x01\x00\x00\x00"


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
                try:
                    raw = bytes.fromhex(bmp_hex)
                except ValueError:
                    continue
                if len(raw) != 16:
                    continue
                widths[cp] = 1
                glyphs[cp * 32 : cp * 32 + 16] = raw
                count += 1
            elif len(bmp_hex) == 64:
                try:
                    raw = bytes.fromhex(bmp_hex)
                except ValueError:
                    continue
                if len(raw) != 32:
                    continue
                widths[cp] = 2
                glyphs[cp * 32 : cp * 32 + 32] = raw
                count += 1

    if count == 0:
        sys.stderr.write(f"ERROR: No valid BMP glyphs parsed from {src_path}\n")
        return 1

    total = len(M23U_HEADER) + len(widths) + len(glyphs)
    if total != 2162696:
        sys.stderr.write(f"ERROR: Unexpected output size {total} (expected 2162696)\n")
        return 1

    dst_abs = os.path.abspath(dst_path)
    dst_dir = os.path.dirname(dst_abs)
    os.makedirs(dst_dir, exist_ok=True)

    tmp_path = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="wb", dir=dst_dir, prefix=".unifont.", delete=False
        ) as out:
            tmp_path = out.name
            out.write(M23U_HEADER)
            out.write(widths)
            out.write(glyphs)
        os.chmod(tmp_path, 0o644)
        os.replace(tmp_path, dst_abs)
        tmp_path = None
    finally:
        if tmp_path and os.path.exists(tmp_path):
            os.unlink(tmp_path)

    print(f"Wrote {dst_path} ({total} bytes, {count} BMP glyphs)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
