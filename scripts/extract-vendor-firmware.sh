#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
#
# extract-vendor-firmware.sh
# Runs on the target device (as root) to extract device-owned proprietary
# firmware files STRICTLY READ-ONLY from your own device's super and efs
# partitions. Zero proprietary blobs are redistributed in this repository.
#
# Safety:
#  - Resolves PARTNAME=super and PARTNAME=efs via sysfs
#  - Protects EFS against ext4 journal replay writes using:
#    blockdev --setro + read-only loop device (losetup -r) + mount -o ro,noload
#
# Override SUPER_VND_OFFSET / SUPER_VND_SIZE if your firmware's dynamic super
# partition has different logical partition offsets (check with lpdump).
set -eu

[ "$(id -u)" -eq 0 ] || { echo "ERROR: Run as root." >&2; exit 1; }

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
    if [ "$count" -gt 1 ]; then
        echo "ERROR: Ambiguous PARTNAME=${want} matched $count internal UFS partitions." >&2
        return 1
    fi
    [ "$count" -eq 1 ] && { echo "$found"; return 0; }
    return 1
}

SUPER_DEV="${SUPER_DEV:-$(find_by_partname super || true)}"
EFS_DEV="${EFS_DEV:-$(find_by_partname efs || true)}"
VND_OFFSET="${SUPER_VND_OFFSET:-6023020544}"
VND_SIZE="${SUPER_VND_SIZE:-1146445824}"

[ -b "${SUPER_DEV:-}" ] || { echo "ERROR: PARTNAME=super not found (override via SUPER_DEV)." >&2; exit 1; }

MNT_VND="/run/.extract_vnd.$$"
MNT_EFS="/run/.extract_efs.$$"
EFS_LOOP=""

cleanup() {
    umount "$MNT_VND" 2>/dev/null || true
    umount "$MNT_EFS" 2>/dev/null || true
    [ -n "$EFS_LOOP" ] && losetup -d "$EFS_LOOP" 2>/dev/null || true
    rmdir "$MNT_VND" "$MNT_EFS" 2>/dev/null || true
}
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM
trap cleanup EXIT

mkdir -p "$MNT_VND" "$MNT_EFS" /vendor/firmware /lib/firmware/qca /lib/firmware/wlan/qca_cld

echo "=== 1. Mounting vendor slice read-only from $SUPER_DEV (offset=$VND_OFFSET, size=$VND_SIZE) ==="
echo "NOTE: If mount fails, inspect your device's exact super LP offsets with lpdump and export SUPER_VND_OFFSET / SUPER_VND_SIZE."
blockdev --setro "$SUPER_DEV" 2>/dev/null || true
mount -o ro,loop,noload,offset="$VND_OFFSET",sizelimit="$VND_SIZE" "$SUPER_DEV" "$MNT_VND" 2>/dev/null || \
    mount -o ro,loop,offset="$VND_OFFSET",sizelimit="$VND_SIZE" "$SUPER_DEV" "$MNT_VND"

EXTRACTED=0
for fw in wlanmdsp.mbn tfa98xx.cnt crbtfw21.tlv crnv21.bin crnv21.b71 \
          apbtfw11.tlv apnv11.bin CAMERA_ICP.elf; do
    if [ -f "$MNT_VND/firmware/$fw" ]; then
        install -m 644 -o 0 -g 0 "$MNT_VND/firmware/$fw" "/vendor/firmware/$fw"
        install -m 644 -o 0 -g 0 "$MNT_VND/firmware/$fw" "/lib/firmware/$fw"
        echo "  extracted: $fw"
        EXTRACTED=$((EXTRACTED + 1))
    fi
done

# Extract Qualcomm IPA firmware (lagoon_ipa_fws.*); missing IPA firmware triggers kernel BUG() on /dev/ipa load
IPA_FOUND=0
for ipafw in "$MNT_VND/firmware"/lagoon_ipa_fws.*; do
    [ -f "$ipafw" ] || continue
    bn=$(basename "$ipafw")
    install -m 644 -o 0 -g 0 "$ipafw" "/vendor/firmware/$bn"
    install -m 644 -o 0 -g 0 "$ipafw" "/lib/firmware/$bn"
    echo "  extracted: $bn"
    EXTRACTED=$((EXTRACTED + 1))
    [ "$bn" = "lagoon_ipa_fws.mdt" ] && IPA_FOUND=1
done

for bt in crbtfw21.tlv crnv21.bin crnv21.b71 apbtfw11.tlv apnv11.bin; do
    [ -f "/lib/firmware/$bt" ] && ln -sf "/lib/firmware/$bt" "/lib/firmware/qca/$bt"
done

if [ -d "$MNT_VND/etc/wifi" ]; then
    mkdir -p /vendor/etc/wifi
    cp -R "$MNT_VND/etc/wifi/." /vendor/etc/wifi/
    chown -R 0:0 /vendor/etc/wifi
    chmod -R go-w /vendor/etc/wifi
    echo "  extracted: vendor/etc/wifi configs"
    EXTRACTED=$((EXTRACTED + 1))
fi

if [ -d "$MNT_VND/firmware/wlan/qca_cld" ]; then
    cp -r "$MNT_VND/firmware/wlan/qca_cld/." /lib/firmware/wlan/qca_cld/
    chown -R 0:0 /lib/firmware/wlan/qca_cld
    chmod -R go-w /lib/firmware/wlan/qca_cld
    echo "  extracted: wlan/qca_cld configs"
    EXTRACTED=$((EXTRACTED + 1))
fi

chown -R 0:0 /vendor/firmware /lib/firmware/qca
chmod -R go-w /vendor/firmware /lib/firmware/qca

if [ "$EXTRACTED" -eq 0 ]; then
    echo "ERROR: No firmware files were extracted from $MNT_VND/firmware. Check SUPER_VND_OFFSET / SUPER_VND_SIZE." >&2
    exit 1
fi
if [ "$IPA_FOUND" -eq 0 ]; then
    echo "ERROR: lagoon_ipa_fws.mdt was not found in $MNT_VND/firmware. Verify SUPER_VND_OFFSET / SUPER_VND_SIZE." >&2
    exit 1
fi

echo "=== 2. Reading factory Wi-Fi MAC strictly read-only from EFS (optional) ==="
if [ -b "${EFS_DEV:-}" ]; then
    # Guarantee zero writes to EFS (prevents ext4 journal replay!)
    blockdev --setro "$EFS_DEV" 2>/dev/null || true
    EFS_LOOP=$(losetup -r -f --show "$EFS_DEV" 2>/dev/null || true)
    if [ -n "$EFS_LOOP" ] && mount -o ro,noload "$EFS_LOOP" "$MNT_EFS" 2>/dev/null; then
        if [ -f "$MNT_EFS/wifi/.mac.info" ]; then
            MAC_RAW=$(tr -d ':\r\n ' < "$MNT_EFS/wifi/.mac.info" | tr 'a-f' 'A-F')
            if [ "${#MAC_RAW}" -eq 12 ]; then
                rm -f /lib/firmware/wlan/qca_cld/wlan_mac.bin
                printf "Intf0MacAddress=%s\nEND\n" "$MAC_RAW" > /lib/firmware/wlan/qca_cld/wlan_mac.bin
                chown 0:0 /lib/firmware/wlan/qca_cld/wlan_mac.bin
                chmod 644 /lib/firmware/wlan/qca_cld/wlan_mac.bin
                echo "  wrote factory MAC to /lib/firmware/wlan/qca_cld/wlan_mac.bin"
            fi
        fi
    else
        echo "  skipped EFS MAC read (mount -o ro,noload not applicable or unavailable)"
    fi
fi

sync
echo "=== Done! Extracted $EXTRACTED vendor firmware item(s) locally from this device. ==="
