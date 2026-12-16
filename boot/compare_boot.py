#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
"""Inspect and verify Android Boot Image v2 headers against a stock boot.img."""
import argparse
import hashlib
import struct
import sys

MAX_BOOT_SIZE = 100663296  # 96 MiB


def align(n, pg):
    return ((n + pg - 1) // pg) * pg


def parse(path):
    d = open(path, "rb").read()
    if len(d) < 1660:
        raise ValueError(f"{path}: file too small ({len(d)} bytes) to be a boot image v2")
    (ksz, kaddr, rsz, raddr, ssz, saddr, taddr, pg, hver, osver) = struct.unpack("<10I", d[8:48])
    name = d[48:64].rstrip(b"\x00").decode("ascii", "replace")
    cmd = (d[64:576].rstrip(b"\x00") + d[608:1632].rstrip(b"\x00")).decode("ascii", "replace")
    id_digest = d[576:608]
    rdtb_sz, rdtb_off, hsz = struct.unpack("<IQI", d[1632:1648])
    dtb_sz, dtb_addr = struct.unpack("<IQ", d[1648:1660])
    return dict(
        path=path, data=d, total=len(d), magic=d[:8], hver=hver, hsz=hsz, pg=pg,
        osver=osver, name=name, ksz=ksz, kaddr=kaddr, rsz=rsz, raddr=raddr,
        ssz=ssz, saddr=saddr, taddr=taddr, id_digest=id_digest,
        rdtb_sz=rdtb_sz, rdtb_off=rdtb_off, dtb_sz=dtb_sz, dtb_addr=dtb_addr, cmd=cmd,
    )


def extract_sections(info):
    pg = info["pg"]
    if pg < 2048 or (pg & (pg - 1)) != 0:
        return None, f"invalid page size {pg}"
    off = pg
    k_off = off
    off += align(info["ksz"], pg)
    r_off = off
    off += align(info["rsz"], pg)
    s_off = off
    off += align(info["ssz"], pg)
    rdtb_off = off
    off += align(info["rdtb_sz"], pg)
    dtb_off = off
    off += align(info["dtb_sz"], pg)
    if info["total"] < off:
        return None, f"truncated image: file is {info['total']} bytes, header requires at least {off} bytes"
    d = info["data"]
    return dict(
        expected_size=off,
        kernel=d[k_off:k_off + info["ksz"]],
        ramdisk=d[r_off:r_off + info["rsz"]],
        second=d[s_off:s_off + info["ssz"]],
        rdtb=d[rdtb_off:rdtb_off + info["rdtb_sz"]],
        dtb=d[dtb_off:dtb_off + info["dtb_sz"]],
    ), None


def print_info(info):
    print(f"=== {info['path']} ===")
    for k in ("total", "magic", "hver", "hsz", "pg", "name", "ksz", "rsz", "dtb_sz"):
        print(f"  {k}: {info[k]}")
    for k in ("osver", "kaddr", "raddr", "saddr", "taddr", "dtb_addr"):
        print(f"  {k}: {hex(info[k])}")
    print(f"  cmd: {info['cmd']}")


def verify(stock_path, custom_path, ignore_cmdline=False):
    s = parse(stock_path)
    c = parse(custom_path)
    print_info(s)
    print_info(c)

    errors = []
    if s["magic"] != b"ANDROID!":
        errors.append(f"stock magic invalid: {s['magic']!r}")
    if c["magic"] != b"ANDROID!":
        errors.append(f"custom magic invalid: {c['magic']!r}")
    if c["hver"] != 2 or c["hsz"] != 1660:
        errors.append(f"custom header version/size invalid: v{c['hver']} size={c['hsz']}")
    if c["total"] > MAX_BOOT_SIZE:
        errors.append(f"custom boot.img {c['total']} exceeds 96 MiB limit ({MAX_BOOT_SIZE})")
    if c["ksz"] <= 0 or c["rsz"] <= 0 or c["dtb_sz"] <= 0:
        errors.append(f"custom image missing section: ksz={c['ksz']} rsz={c['rsz']} dtb_sz={c['dtb_sz']}")

    fields = ["hver", "hsz", "pg", "osver", "name", "kaddr", "raddr", "saddr", "taddr", "dtb_addr"]
    if not ignore_cmdline:
        fields.append("cmd")
    for field in fields:
        if s[field] != c[field]:
            errors.append(f"mismatch on {field}: stock={s[field]!r} custom={c[field]!r}")

    s_sec, s_err = extract_sections(s)
    if s_err:
        errors.append(f"stock image layout error: {s_err}")
    c_sec, c_err = extract_sections(c)
    if c_err:
        errors.append(f"custom image layout error: {c_err}")

    if c_sec is not None:
        if c["total"] != c_sec["expected_size"]:
            errors.append(
                f"custom image size mismatch: file is {c['total']} bytes, expected exact page-aligned {c_sec['expected_size']} bytes"
            )
        if len(c_sec["kernel"]) < 60 or c_sec["kernel"][56:60] != b"ARMd":
            errors.append("custom kernel section missing ARM64 Image magic 'ARMd' at offset 56")
        valid_rd_magics = (b"\x1f\x8b", b"070701", b"070702", b"\xfd7zXZ\x00", b"\x04\"M\x18", b"(\xb5/\xfd")
        if not any(c_sec["ramdisk"].startswith(m) for m in valid_rd_magics):
            errors.append("custom ramdisk section missing valid gzip/cpio/xz/lz4/zstd magic")
        if len(c_sec["dtb"]) < 4 or c_sec["dtb"][:4] != b"\xd0\x0d\xfe\xed":
            errors.append("custom DTB section missing FDT magic 0xd00dfeed")
        h = hashlib.sha1()
        for blob in (c_sec["kernel"], c_sec["ramdisk"], c_sec["second"], c_sec["rdtb"], c_sec["dtb"]):
            h.update(blob)
            h.update(struct.pack("<I", len(blob)))
        expected_id = h.digest().ljust(32, b"\x00")
        if c["id_digest"] != expected_id:
            errors.append("custom header SHA-1 id digest does not match payload sections")
        if s_sec is not None and c_sec["dtb"] != s_sec["dtb"]:
            errors.append(
                f"custom DTB bytes do not match stock DTB (stock={len(s_sec['dtb'])}B custom={len(c_sec['dtb'])}B)"
            )

    if errors:
        print("\nVERIFICATION FAILED:")
        for e in errors:
            print(f"  ERROR: {e}")
        return 1

    print("\nVERIFICATION PASSED: custom boot.img matches stock header invariants, payload integrity, and DTB.")
    return 0


def main():
    ap = argparse.ArgumentParser(description="Inspect or verify Android Boot Image v2 headers.")
    ap.add_argument("--verify", action="store_true", help="Verify custom boot.img against stock boot.img (strict)")
    ap.add_argument("--ignore-cmdline", action="store_true", help="Allow kernel cmdline differences during --verify")
    ap.add_argument("images", nargs="+", help="boot.img file(s); with --verify pass <stock> <custom>")
    args = ap.parse_args()

    if args.verify:
        if len(args.images) != 2:
            ap.error("--verify requires exactly two images: <stock_boot.img> <custom_boot.img>")
        sys.exit(verify(args.images[0], args.images[1], ignore_cmdline=args.ignore_cmdline))

    for p in args.images:
        print_info(parse(p))


if __name__ == "__main__":
    main()
