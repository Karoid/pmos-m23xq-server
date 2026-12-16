#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
#
# Builds Stage 1 initramfs + rootfs, packs Android Boot Image v2 matching your
# stock boot.img header invariants, verifies the header, and creates Odin .tar.md5
# packages for both boot.img and cache.img.
set -euo pipefail

WORK="${WORK:-$(cd "$(dirname "$0")/.." && pwd)}"
OUT="$WORK/out"
KERNEL="${KERNEL:-$OUT/kernel/arch/arm64/boot/Image}"
STOCK_BOOT="${STOCK_BOOT:-$WORK/backup/stock-boot.img}"
DTB="${DTB:-$WORK/backup/unpacked/dtb}"
SSH_PUB="${SSH_PUB:-$WORK/ssh_key.pub}"

# Security gate: require explicit user password and SSH public key
if [ -z "${PMOS_PASSWORD:-}" ] || [ "${PMOS_PASSWORD}" = "CHANGE_ME_BEFORE_FLASHING" ] || [ "${#PMOS_PASSWORD}" -lt 8 ]; then
    echo "ERROR: Export a strong PMOS_PASSWORD (>= 8 chars) before running pack_and_verify.sh." >&2
    exit 1
fi
if [ -n "${PMOS_ROOT_PASSWORD:-}" ] && { [ "${PMOS_ROOT_PASSWORD}" = "CHANGE_ME_BEFORE_FLASHING" ] || [ "${#PMOS_ROOT_PASSWORD}" -lt 8 ]; }; then
    echo "ERROR: PMOS_ROOT_PASSWORD must be >= 8 chars and not a placeholder (or leave unset to lock root)." >&2
    exit 1
fi
test -f "$SSH_PUB"    || { echo "ERROR: Missing SSH public key: $SSH_PUB" >&2; exit 1; }
test -f "$KERNEL"     || { echo "ERROR: Missing compiled kernel: $KERNEL" >&2; exit 1; }
test -f "$STOCK_BOOT" || { echo "ERROR: Missing stock boot.img backup: $STOCK_BOOT" >&2; exit 1; }
test -f "$DTB"        || { echo "ERROR: Missing stock DTB: $DTB" >&2; exit 1; }

umask 077
mkdir -p "$OUT"
SSH_PUB_REAL="$(readlink -f "$SSH_PUB")"

DOCKER_ENV_ARGS=(-e PMOS_PASSWORD -e SSH_PUB_PATH=/run/m23xq_ssh_key.pub -e OUT_UID="$(id -u)" -e OUT_GID="$(id -g)")
if [ -n "${PMOS_ROOT_PASSWORD:-}" ]; then
    export PMOS_ROOT_PASSWORD
    DOCKER_ENV_ARGS+=(-e PMOS_ROOT_PASSWORD)
fi

echo "=== 1. Building Stage 1 rootfs & initramfs ==="
docker run --rm --platform linux/arm64 \
    "${DOCKER_ENV_ARGS[@]}" \
    -v "$WORK:/work" \
    -v "$SSH_PUB_REAL:/run/m23xq_ssh_key.pub:ro" \
    alpine:3.21 /work/boot/build_stage1_rootfs.sh

echo "=== 2. Packing Android Boot Image v2 (inheriting stock header invariants) ==="
python3 "$WORK/boot/mkbootimg_v2.py" \
    --from-stock "$STOCK_BOOT" \
    --kernel "$KERNEL" \
    --ramdisk "$OUT/initramfs.cpio.gz" \
    --dtb "$DTB" \
    --output "$OUT/pmos-m23xq-boot.img"

echo "=== 3. Verifying custom boot.img header invariants against stock ==="
python3 "$WORK/boot/compare_boot.py" --verify "$STOCK_BOOT" "$OUT/pmos-m23xq-boot.img"

echo "=== 4. Creating Odin .tar.md5 packages (boot.img, cache.img, and stock recovery) ==="
cp "$OUT/pmos-m23xq-boot.img" "$OUT/boot.img"
(cd "$OUT" && tar -H ustar -c boot.img > pmos-m23xq-boot.tar && md5sum -t pmos-m23xq-boot.tar >> pmos-m23xq-boot.tar && mv pmos-m23xq-boot.tar pmos-m23xq-boot.tar.md5 && rm -f boot.img)

cp "$OUT/stage1-cache-pmos_root.img" "$OUT/cache.img"
(cd "$OUT" && tar -H ustar -c cache.img > stage1-cache-pmos_root.tar && md5sum -t stage1-cache-pmos_root.tar >> stage1-cache-pmos_root.tar && mv stage1-cache-pmos_root.tar stage1-cache-pmos_root.tar.md5 && rm -f cache.img)
chmod 600 "$OUT/stage1-cache-pmos_root.img" "$OUT/stage1-cache-pmos_root.tar.md5"

cp "$STOCK_BOOT" "$OUT/boot.img"
(cd "$OUT" && tar -H ustar -c boot.img > stock-boot-recovery.tar && md5sum -t stock-boot-recovery.tar >> stock-boot-recovery.tar && mv stock-boot-recovery.tar stock-boot-recovery.tar.md5 && rm -f boot.img)

echo "=== 5. SHA-256 summary (DO NOT redistribute built images — they contain your SSH key/firmware) ==="
sha256sum "$OUT/pmos-m23xq-boot.img" "$OUT/pmos-m23xq-boot.tar.md5" "$OUT/stage1-cache-pmos_root.img" "$OUT/stage1-cache-pmos_root.tar.md5" "$OUT/stock-boot-recovery.tar.md5"
ls -lh "$OUT/pmos-m23xq-boot.img" "$OUT/pmos-m23xq-boot.tar.md5" "$OUT/stage1-cache-pmos_root.img" "$OUT/stage1-cache-pmos_root.tar.md5" "$OUT/stock-boot-recovery.tar.md5"
