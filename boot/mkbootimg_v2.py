#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
"""Pack Android Boot Image v2 matching your device's stock boot.img header invariants."""
import argparse
import hashlib
import struct
import sys


def pad(blob: bytes, pg: int) -> bytes:
    rem = len(blob) % pg
    return blob if rem == 0 else blob + b"\x00" * (pg - rem)


def read_stock_header(path: str) -> dict:
    d = open(path, "rb").read(1660)
    if len(d) < 1660 or d[:8] != b"ANDROID!":
        sys.exit(f"ERROR: {path} is not a valid Android Boot Image v2")
    (ksz, kaddr, rsz, raddr, ssz, saddr, taddr, pg, hver, osver) = struct.unpack("<10I", d[8:48])
    if hver != 2:
        sys.exit(f"ERROR: {path} has header_version={hver}, expected 2")
    board = d[48:64].rstrip(b"\x00").decode("ascii", "replace")
    cmdline = (d[64:576].rstrip(b"\x00") + d[608:1632].rstrip(b"\x00")).decode("ascii", "replace")
    _, _, hsz = struct.unpack("<IQI", d[1632:1648])
    _, dtb_addr = struct.unpack("<IQ", d[1648:1660])
    if hsz != 1660:
        sys.exit(f"ERROR: {path} has header_size={hsz}, expected 1660")
    return dict(
        board=board, os_version=osver, pagesize=pg,
        kernel_addr=kaddr, ramdisk_addr=raddr, second_addr=saddr,
        tags_addr=taddr, dtb_addr=dtb_addr, cmdline=cmdline,
    )


def align(n: int, pg: int) -> int:
    return ((n + pg - 1) // pg) * pg


def extract_dtb_from_stock(stock_path: str, out_dtb: str) -> None:
    d = open(stock_path, "rb").read()
    if len(d) < 1660 or d[:8] != b"ANDROID!":
        sys.exit(f"ERROR: {stock_path} is not a valid Android Boot Image v2")
    (ksz, _, rsz, _, ssz, _, _, pg, hver, _) = struct.unpack("<10I", d[8:48])
    if hver != 2:
        sys.exit(f"ERROR: {stock_path} has header_version={hver}, expected 2")
    rdtb_sz, _, hsz = struct.unpack("<IQI", d[1632:1648])
    dtb_sz, _ = struct.unpack("<IQ", d[1648:1660])
    if hsz != 1660 or dtb_sz == 0:
        sys.exit(f"ERROR: {stock_path} has invalid header_size={hsz} or dtb_size={dtb_sz}")
    if pg < 2048 or (pg & (pg - 1)) != 0:
        sys.exit(f"ERROR: {stock_path} has invalid pagesize={pg}")
    dtb_off = pg + align(ksz, pg) + align(rsz, pg) + align(ssz, pg) + align(rdtb_sz, pg)
    if dtb_off + dtb_sz > len(d):
        sys.exit(f"ERROR: {stock_path} is truncated (DTB ends at {dtb_off + dtb_sz}, file is {len(d)})")
    dtb = d[dtb_off:dtb_off + dtb_sz]
    if dtb[:4] != b"\xd0\x0d\xfe\xed":
        sys.exit(f"ERROR: extracted DTB missing FDT magic: {dtb[:4].hex()}")
    import os
    parent = os.path.dirname(os.path.abspath(out_dtb))
    if parent:
        os.makedirs(parent, exist_ok=True)
    open(out_dtb, "wb").write(dtb)
    print(f"Extracted DTB ({len(dtb)} bytes) from {stock_path} -> {out_dtb}")


def main():
    ap = argparse.ArgumentParser(description="Pack Android Boot Image v2 or extract DTB from stock boot.img.")
    ap.add_argument("--kernel")
    ap.add_argument("--ramdisk")
    ap.add_argument("--dtb")
    ap.add_argument("--output")
    ap.add_argument("--from-stock", help="Read board/os-version/addresses/default cmdline from stock boot.img")
    ap.add_argument("--extract-dtb", help="Extract the stock DTB from --from-stock into this file path and exit")
    ap.add_argument("--cmdline", default=None)
    ap.add_argument("--board", default=None)
    ap.add_argument("--os-version", type=lambda x: int(x, 0), default=None)
    ap.add_argument("--pagesize", type=int, default=None)
    ap.add_argument("--kernel-addr", type=lambda x: int(x, 0), default=None)
    ap.add_argument("--ramdisk-addr", type=lambda x: int(x, 0), default=None)
    ap.add_argument("--second-addr", type=lambda x: int(x, 0), default=None)
    ap.add_argument("--tags-addr", type=lambda x: int(x, 0), default=None)
    ap.add_argument("--dtb-addr", type=lambda x: int(x, 0), default=None)
    args = ap.parse_args()

    if args.extract_dtb:
        if not args.from_stock:
            ap.error("--extract-dtb requires --from-stock <stock-boot.img>")
        extract_dtb_from_stock(args.from_stock, args.extract_dtb)
        return

    for req_name, req_val in [("--kernel", args.kernel), ("--ramdisk", args.ramdisk), ("--dtb", args.dtb), ("--output", args.output)]:
        if not req_val:
            ap.error(f"{req_name} is required when packing a boot image")

    defaults = {
        "board": None,
        "os_version": None,
        "pagesize": None,
        "kernel_addr": None,
        "ramdisk_addr": None,
        "second_addr": None,
        "tags_addr": None,
        "dtb_addr": None,
        "cmdline": None,
    }
    if args.from_stock:
        defaults.update(read_stock_header(args.from_stock))

    board = args.board if args.board is not None else defaults["board"]
    os_version = args.os_version if args.os_version is not None else defaults["os_version"]
    pagesize = args.pagesize if args.pagesize is not None else defaults["pagesize"]
    kernel_addr = args.kernel_addr if args.kernel_addr is not None else defaults["kernel_addr"]
    ramdisk_addr = args.ramdisk_addr if args.ramdisk_addr is not None else defaults["ramdisk_addr"]
    second_addr = args.second_addr if args.second_addr is not None else defaults["second_addr"]
    tags_addr = args.tags_addr if args.tags_addr is not None else defaults["tags_addr"]
    dtb_addr = args.dtb_addr if args.dtb_addr is not None else defaults["dtb_addr"]
    cmdline = args.cmdline if args.cmdline is not None else defaults["cmdline"]

    missing = [
        flag for flag, val in [
            ("--board", board),
            ("--os-version", os_version),
            ("--pagesize", pagesize),
            ("--kernel-addr", kernel_addr),
            ("--ramdisk-addr", ramdisk_addr),
            ("--second-addr", second_addr),
            ("--tags-addr", tags_addr),
            ("--dtb-addr", dtb_addr),
            ("--cmdline", cmdline),
        ]
        if val is None or (flag == "--cmdline" and not val)
    ]
    if missing:
        sys.exit(
            "ERROR: Pass --from-stock <stock-boot.img> OR specify all header fields explicitly. "
            f"Missing: {', '.join(missing)}"
        )

    if pagesize < 2048 or (pagesize & (pagesize - 1)) != 0:
        sys.exit(f"ERROR: Invalid pagesize {pagesize} (must be a power of 2 >= 2048)")

    kernel = open(args.kernel, "rb").read()
    ramdisk = open(args.ramdisk, "rb").read()
    dtb = open(args.dtb, "rb").read()

    if len(kernel) < 60 or kernel[56:60] != b"ARMd":
        sys.exit(f"ERROR: Kernel missing ARM64 magic ARMd: {kernel[56:60]!r}")
    if len(dtb) < 4 or dtb[:4] != b"\xd0\x0d\xfe\xed":
        sys.exit(f"ERROR: DTB missing FDT magic: {dtb[:4].hex()}")

    cmdline_bytes = cmdline.encode("ascii")
    if len(cmdline_bytes) > 511 + 1023:
        sys.exit(f"ERROR: cmdline too long ({len(cmdline_bytes)} bytes, max 1534)")
    cmd_main = cmdline_bytes[:511].ljust(512, b"\x00")
    cmd_extra = cmdline_bytes[511:].ljust(1024, b"\x00")
    board_bytes = board.encode("ascii")[:15].ljust(16, b"\x00")

    h = hashlib.sha1()
    for blob in (kernel, ramdisk, b"", b"", dtb):
        h.update(blob)
        h.update(struct.pack("<I", len(blob)))
    id_digest = h.digest().ljust(32, b"\x00")

    header_size = 1660
    header = bytearray()
    header += b"ANDROID!"
    header += struct.pack(
        "<10I",
        len(kernel), kernel_addr,
        len(ramdisk), ramdisk_addr,
        0, second_addr,
        tags_addr, pagesize,
        2, os_version,
    )
    header += board_bytes
    header += cmd_main
    header += id_digest
    header += cmd_extra
    header += struct.pack("<IQI", 0, 0, header_size)
    header += struct.pack("<IQ", len(dtb), dtb_addr)
    if len(header) != header_size:
        sys.exit(f"ERROR: Internal header size mismatch: {len(header)}")

    out = pad(bytes(header), pagesize)
    out += pad(kernel, pagesize)
    out += pad(ramdisk, pagesize)
    out += pad(dtb, pagesize)

    max_boot = 100663296
    if len(out) > max_boot:
        sys.exit(f"ERROR: boot.img {len(out)} exceeds 96 MiB ({max_boot})")

    open(args.output, "wb").write(out)
    print(f"Wrote {args.output}: {len(out)} bytes ({len(out)/1024/1024:.2f} MiB)")
    print(f"  board={board} os_version={hex(os_version)} kernel={len(kernel)} ramdisk={len(ramdisk)} dtb={len(dtb)}")


if __name__ == "__main__":
    main()
