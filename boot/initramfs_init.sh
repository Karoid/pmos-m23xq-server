#!/bin/busybox sh
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
#
# Minimal resilient initramfs for Samsung Galaxy Buddy2 (SM-M236L / m23xq)
# Brings up USB ConfigFS NCM networking (172.16.42.1/24 + unudhcpd) and mounts
# LABEL=pmOS_root (preferring PARTNAME=userdata, then PARTNAME=cache).

/bin/busybox mkdir -p /proc /sys /dev /run /tmp /sysroot /etc
/bin/busybox --install -s /bin

mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev || true
mkdir -p /dev/pts /dev/shm /sys/kernel/config
mount -t devpts devpts /dev/pts || true
mount -t configfs configfs /sys/kernel/config || true

log() {
    echo "[pmos-init] $*" > /dev/kmsg 2>/dev/null || true
    echo "[pmos-init] $*"
}

setup_usb_gadget() {
    CFG=/sys/kernel/config/usb_gadget
    [ -d "$CFG" ] || { log "configfs usb_gadget missing"; return 1; }

    UDC=""
    for i in 1 2 3 4 5 6 7 8 9 10; do
        UDC=$(ls /sys/class/udc 2>/dev/null | head -n 1)
        [ -n "$UDC" ] && break
        sleep 0.5
    done
    [ -n "$UDC" ] || { log "no UDC found"; return 1; }

    G="$CFG/g1"
    mkdir -p "$G"
    echo 0x18D1 > "$G/idVendor"
    echo 0xD001 > "$G/idProduct"
    echo 0x0200 > "$G/bcdUSB"
    mkdir -p "$G/strings/0x409"
    echo "Samsung" > "$G/strings/0x409/manufacturer"
    echo "Galaxy Buddy2 Linux Server" > "$G/strings/0x409/product"
    echo "m23xq-pmos" > "$G/strings/0x409/serialnumber"

    mkdir -p "$G/configs/c.1/strings/0x409"
    echo "USB Network" > "$G/configs/c.1/strings/0x409/configuration"
    echo 500 > "$G/configs/c.1/MaxPower"

    FUNC=""
    for candidate in ncm.usb0 rndis.usb0 ecm.usb0; do
        if mkdir -p "$G/functions/$candidate" 2>/dev/null; then
            FUNC="$candidate"
            break
        fi
    done
    [ -n "$FUNC" ] || { log "no usb network gadget function available"; return 1; }

    # Locally-administered synthetic MACs for host USB NCM consistency
    echo "02:23:6c:00:00:01" > "$G/functions/$FUNC/dev_addr" 2>/dev/null || true
    echo "02:23:6c:00:00:02" > "$G/functions/$FUNC/host_addr" 2>/dev/null || true

    ln -sf "$G/functions/$FUNC" "$G/configs/c.1/"
    echo "$UDC" > "$G/UDC" 2>/dev/null || { log "failed to bind UDC $UDC"; return 1; }
    log "USB gadget active: $FUNC on $UDC"

    sleep 1
    IFACE=$(cat "$G/functions/$FUNC/ifname" 2>/dev/null || true)
    if [ -z "$IFACE" ] || ! ip link show "$IFACE" >/dev/null 2>&1; then
        IFACE=""
        for n in ncm0 usb0 rndis0; do
            if ip link show "$n" >/dev/null 2>&1; then
                IFACE="$n"
                break
            fi
        done
    fi
    if [ -n "$IFACE" ]; then
        ip addr flush dev "$IFACE" 2>/dev/null || true
        ip addr add 172.16.42.1/24 dev "$IFACE"
        ip link set "$IFACE" up
        if [ -x /usr/bin/unudhcpd ]; then
            /usr/bin/unudhcpd -i "$IFACE" -s 172.16.42.1 -c 172.16.42.2 &
            log "USB IP 172.16.42.1/24 up on $IFACE (unudhcpd active)"
        else
            log "USB IP 172.16.42.1/24 up on $IFACE (configure host static IP 172.16.42.2/24)"
        fi
    else
        log "No USB net iface found in: $(ls /sys/class/net)"
    fi
}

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
    [ "$count" -eq 1 ] && { echo "$found"; return 0; }
    return 1
}

halt_with_error() {
    log "FATAL BOOT ERROR: $*"
    log "Host can inspect pstore/dmesg or reflash stock boot.img via Download Mode (VolUp+VolDn+USB)."
    # Opt-in debug shell ONLY if a telnetd-capable busybox was explicitly bundled
    if grep -q "pmos.debug-shell" /proc/cmdline && busybox --list 2>/dev/null | grep -qx telnetd; then
        log "Opt-in pmos.debug-shell active on 172.16.42.1:23 (unauthenticated local USB only)"
        echo "root::0:0:root:/root:/bin/sh" > /etc/passwd
        busybox telnetd -l /bin/sh -b 172.16.42.1:23 || true
    fi
    while true; do
        sleep 60
    done
}

log "Starting m23xq Linux server initramfs"
setup_usb_gadget || true

if grep -q "pmos.debug-shell" /proc/cmdline; then
    halt_with_error "pmos.debug-shell requested via cmdline"
fi

try_mount_root() {
    cand="$1"
    reason="$2"
    [ -b "$cand" ] || return 1
    log "Trying root candidate $cand ($reason)"
    if [ -x /sbin/e2fsck ]; then
        fsck_rc=0
        /sbin/e2fsck -p "$cand" || fsck_rc=$?
        if [ "$fsck_rc" -ge 4 ]; then
            log "WARN: e2fsck failed on $cand ($reason) with code $fsck_rc; trying fallback"
            return 1
        fi
    fi
    if ! mount -t ext4 -o rw,noatime "$cand" /sysroot 2>/dev/null; then
        log "WARN: failed to mount $cand ($reason)"
        return 1
    fi
    if [ ! -x /sysroot/sbin/init ]; then
        log "WARN: /sysroot/sbin/init missing on $cand ($reason); unmounting for fallback"
        umount /sysroot 2>/dev/null || true
        return 1
    fi
    ROOT_DEV="$cand"
    return 0
}

# Wait up to 10s for UFS block devices (both userdata and cache) to finish enumerating
for i in $(seq 1 20); do
    UD_CAND=$(find_by_partname userdata || true)
    CA_CAND=$(find_by_partname cache || true)
    if [ -n "$UD_CAND" ] && [ -n "$CA_CAND" ]; then
        break
    fi
    sleep 0.5
done

# Boot priority with automatic fallback:
#   1. PARTNAME=userdata with LABEL=pmOS_root (promoted Stage 2 rootfs)
#   2. PARTNAME=cache with LABEL=pmOS_root or LABEL=cache_old (Stage 1 / instant fallback)
#   3. Any other block device with LABEL=pmOS_root
ROOT_DEV=""
UD_CAND=$(find_by_partname userdata || true)
if [ -n "$UD_CAND" ] && [ "$(blkid -s LABEL -o value "$UD_CAND" 2>/dev/null || true)" = "pmOS_root" ]; then
    try_mount_root "$UD_CAND" "userdata LABEL=pmOS_root" || true
fi

if [ -z "$ROOT_DEV" ]; then
    CA_CAND=$(find_by_partname cache || true)
    if [ -n "$CA_CAND" ]; then
        CA_LBL=$(blkid -s LABEL -o value "$CA_CAND" 2>/dev/null || true)
        if [ "$CA_LBL" = "pmOS_root" ] || [ "$CA_LBL" = "cache_old" ]; then
            try_mount_root "$CA_CAND" "cache LABEL=$CA_LBL" || true
        fi
    fi
fi

if [ -z "$ROOT_DEV" ]; then
    for cand in $(blkid -t LABEL="pmOS_root" -o device 2>/dev/null || true); do
        if try_mount_root "$cand" "generic LABEL=pmOS_root"; then
            break
        fi
    done
fi

if [ -z "$ROOT_DEV" ]; then
    blkid > /dev/kmsg 2>/dev/null || true
    halt_with_error "No valid rootfs (with /sbin/init) found on userdata, cache, or LABEL=pmOS_root"
fi

log "Mounted verified root partition: $ROOT_DEV"

killall unudhcpd 2>/dev/null || true

log "Switching root to $ROOT_DEV (/sbin/init)"
mount --move /dev /sysroot/dev || true
mount --move /proc /sysroot/proc || true
mount --move /sys /sysroot/sys || true
exec switch_root /sysroot /sbin/init
