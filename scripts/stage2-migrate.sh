#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
#
# Migrates Stage 1 rootfs from PARTNAME=cache to PARTNAME=userdata (~107 GiB).
# Safety guards:
#  - Resolves block devices dynamically via sysfs PARTNAME (never blind sdaN)
#  - Verifies SM-M236L device model (unless --force-model is passed)
#  - Verifies current root (/) is on PARTNAME=cache and userdata >= 32 GiB
#  - Requires explicit interactive typed confirmation before formatting
#  - Formats userdata with temporary LABEL=pmOS_staging so interrupted copies
#    leave Stage 1 cache untouched and bootable
#  - Runs e2fsck -fn on userdata BEFORE promoting it to LABEL=pmOS_root
#  - Pins both userdata and Stage 1 cache /etc/fstab entries to unique UUIDs
#    and leaves mounted cache's label untouched (automatic fallback; optional
#    manual relabel to cache_old after rebooting into userdata)
set -eu

FORCE_MODEL=0
[ "${1:-}" = "--force-model" ] && FORCE_MODEL=1

[ "$(id -u)" -eq 0 ] || { echo "ERROR: Must run as root." >&2; exit 1; }

find_by_partname() {
    want="$1"
    found=""
    count=0
    for ue in /sys/class/block/sd*/uevent; do
        [ -r "$ue" ] || continue
        if grep -q "^PARTNAME=${want}$" "$ue" 2>/dev/null; then
            devname=$(sed -n 's/^DEVNAME=//p' "$ue" | head -n 1)
            if [ -b "/dev/$devname" ]; then
                found="/dev/$devname"
                count=$((count + 1))
            fi
        fi
    done
    if [ "$count" -eq 0 ]; then
        for ue in /sys/class/block/*/uevent; do
            [ -r "$ue" ] || continue
            case "$ue" in */mmcblk*/*|*/loop*/*|*/ram*/*|*/zram*/*) continue ;; esac
            if grep -q "^PARTNAME=${want}$" "$ue" 2>/dev/null; then
                devname=$(sed -n 's/^DEVNAME=//p' "$ue" | head -n 1)
                if [ -b "/dev/$devname" ]; then
                    found="/dev/$devname"
                    count=$((count + 1))
                fi
            fi
        done
    fi
    if [ "$count" -gt 1 ]; then
        echo "ERROR: Ambiguous PARTNAME=${want} matched $count block devices." >&2
        return 1
    fi
    [ "$count" -eq 1 ] && { echo "$found"; return 0; }
    return 1
}

echo "=== 1. Pre-flight safety checks ==="
MODEL=$(tr ' ' '\n' < /proc/cmdline | sed -n 's/^androidboot\.em\.model=//p' | head -n 1 || true)
echo "Detected model: ${MODEL:-unknown}"
if [ "$FORCE_MODEL" -ne 1 ] && [ "$MODEL" != "SM-M236L" ]; then
    echo "ERROR: Verified only on SM-M236L (detected: '${MODEL:-unknown}')." >&2
    echo "Verify your partition map carefully, then re-run with --force-model if intentional." >&2
    exit 1
fi

USERDATA=$(find_by_partname userdata || true)
CACHE=$(find_by_partname cache || true)
[ -b "${USERDATA:-}" ] || { echo "ERROR: Could not locate PARTNAME=userdata via sysfs." >&2; exit 1; }
[ -b "${CACHE:-}" ]    || { echo "ERROR: Could not locate PARTNAME=cache via sysfs." >&2; exit 1; }

ROOT_SRC=$(findmnt -n -o SOURCE / 2>/dev/null || awk '$2=="/"{print $1; exit}' /proc/mounts)
ROOT_REAL=$(readlink -f "$ROOT_SRC" 2>/dev/null || echo "$ROOT_SRC")
CACHE_REAL=$(readlink -f "$CACHE")
USERDATA_REAL=$(readlink -f "$USERDATA")

if [ "$ROOT_REAL" = "$USERDATA_REAL" ]; then
    echo "ERROR: Root (/) is already running on userdata ($USERDATA_REAL). Aborting." >&2
    exit 1
fi
if [ "$ROOT_REAL" != "$CACHE_REAL" ]; then
    echo "ERROR: Expected Stage 1 root (/) on cache ($CACHE_REAL), found $ROOT_REAL. Aborting." >&2
    exit 1
fi

UD_BYTES=$(blockdev --getsize64 "$USERDATA_REAL")
MIN_BYTES=$((32 * 1024 * 1024 * 1024))
if [ "$UD_BYTES" -lt "$MIN_BYTES" ]; then
    echo "ERROR: userdata ($USERDATA_REAL) is smaller than 32 GiB ($UD_BYTES bytes). Aborting." >&2
    exit 1
fi

echo "  Stage 1 root (cache) : $CACHE_REAL"
echo "  Target (userdata)    : $USERDATA_REAL ($((UD_BYTES / 1024 / 1024 / 1024)) GiB)"
df -h /

echo ""
echo "WARNING: This will PERMANENTLY FORMAT $USERDATA_REAL (PARTNAME=userdata) as ext4,"
echo "         erasing all Android user data. Your super partition is NOT modified."
printf "Type ERASE-USERDATA to continue: "
read -r CONFIRM
if [ "$CONFIRM" != "ERASE-USERDATA" ]; then
    echo "Aborted by user."
    exit 1
fi

SRC=/mnt/srcroot
DST=/mnt/newroot
cleanup() {
    umount "$DST" 2>/dev/null || true
    umount "$SRC" 2>/dev/null || true
    rmdir "$DST" "$SRC" 2>/dev/null || true
}
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM
trap cleanup EXIT

echo "=== 2. Formatting $USERDATA_REAL as ext4 (temporary LABEL=pmOS_staging) ==="
umount "$USERDATA_REAL" 2>/dev/null || true
mkfs.ext4 -F -L pmOS_staging -b 4096 "$USERDATA_REAL"

echo "=== 3. Copying Stage 1 rootfs to $USERDATA_REAL ==="
mkdir -p "$SRC" "$DST"
mount --bind / "$SRC"
mount "$USERDATA_REAL" "$DST"
cp -a "$SRC/." "$DST/"
mkdir -p "$DST/proc" "$DST/sys" "$DST/dev" "$DST/run" "$DST/tmp" \
         "$DST/mnt/vendor/persist" "$DST/vendor/firmware_mnt" "$DST/vendor/firmware-modem"
chmod 1777 "$DST/tmp"
rm -rf "$DST/mnt/srcroot" "$DST/mnt/newroot" "$DST/tmp/"* 2>/dev/null || true

[ -x "$DST/sbin/init" ] || { echo "ERROR: $DST/sbin/init missing after copy! Keeping cache intact." >&2; exit 1; }

# Pin Stage 2 /etc/fstab to userdata's unique UUID (and cache's /etc/fstab to cache's UUID)
# so neither rootfs has an ambiguous LABEL=pmOS_root entry while cache stays untouched as fallback
UD_UUID=$(blkid -s UUID -o value "$USERDATA_REAL" 2>/dev/null || true)
if [ -n "$UD_UUID" ] && [ -f "$DST/etc/fstab" ]; then
    sed -i "s|^LABEL=pmOS_root[[:space:]]|UUID=${UD_UUID} |" "$DST/etc/fstab"
fi
CA_UUID=$(blkid -s UUID -o value "$CACHE_REAL" 2>/dev/null || true)
if [ -n "$CA_UUID" ] && [ -f /etc/fstab ]; then
    sed -i "s|^LABEL=pmOS_root[[:space:]]|UUID=${CA_UUID} |" /etc/fstab
fi

sync
umount "$DST"
umount "$SRC"
rmdir "$DST" "$SRC" 2>/dev/null || true

echo "=== 4. Running e2fsck -fn on $USERDATA_REAL BEFORE promoting label ==="
e2fsck -fn "$USERDATA_REAL"

echo "=== 5. Promoting userdata -> LABEL=pmOS_root (cache preserved untouched as fallback) ==="
# Do NOT run e2label on mounted RW root ($CACHE_REAL) on Linux 4.19 (metadata_csum safety).
# initramfs always prefers PARTNAME=userdata (LABEL=pmOS_root) over cache, and falls back to cache on error.
e2label "$USERDATA_REAL" pmOS_root
sync

echo "=== DONE! Verify blkid before rebooting ==="
blkid "$CACHE_REAL" "$USERDATA_REAL"
echo "Run 'reboot' to boot into userdata, then install Docker."
echo "(Optional after rebooting into userdata: sudo e2label $CACHE_REAL cache_old)"
