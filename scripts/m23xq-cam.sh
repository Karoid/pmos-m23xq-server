#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
#
# On-demand isolated Bionic Vendor CamX bridge (0 MiB idle RAM).
# Mounts device-owned super (system+vendor) and dsp partitions strictly
# read-only during capture/streaming, runs ephemeral hwservicemanager + QTI
# allocator, then terminates and unmounts cleanly.
#
# Note: SUPER_SYS_OFFSET / SUPER_VND_OFFSET defaults match SM-M236L Android 14
# firmware. If your firmware differs, inspect the PARTNAME=super device with
# lpdump and export SUPER_SYS_OFFSET, SUPER_SYS_SIZE, SUPER_VND_OFFSET, SUPER_VND_SIZE.
set -eu

[ "$(id -u)" -eq 0 ] || { echo "ERROR: m23xq-cam must be run as root." >&2; exit 1; }

# Serialize concurrent runs so a second invocation cannot tear down the first
exec 9>/run/m23xq-cam.lock
flock -n 9 || { echo "ERROR: Another m23xq-cam instance is already running." >&2; exit 1; }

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
        echo "ERROR: Ambiguous PARTNAME=${want} matched $count UFS partitions." >&2
        return 1
    fi
    [ "$count" -eq 1 ] && { echo "$found"; return 0; }
    return 1
}

SUPER_DEV="${SUPER_DEV:-$(find_by_partname super || true)}"
DSP_DEV="${DSP_DEV:-$(find_by_partname dsp || true)}"
[ -b "${SUPER_DEV:-}" ] || { echo "ERROR: PARTNAME=super not found (override SUPER_DEV)." >&2; exit 1; }
[ -b "${DSP_DEV:-}" ]   || { echo "ERROR: PARTNAME=dsp not found (override DSP_DEV)." >&2; exit 1; }

ROOT=/run/camx-root
PRIV_LOG=/run/camx-logs
HWS_PID=""
ALLOC_PID=""
DSP_LOOP=""

cleanup() {
    [ -n "$ALLOC_PID" ] && kill -9 "$ALLOC_PID" 2>/dev/null || true
    [ -n "$HWS_PID" ]   && kill -9 "$HWS_PID" 2>/dev/null || true
    for p in /proc/[0-9]*; do
        [ "$(readlink "$p/root" 2>/dev/null)" = "$ROOT" ] && kill -9 "${p#/proc/}" 2>/dev/null || true
    done
    sleep 0.1
    for m in "$ROOT/dev/binderfs" "$ROOT/vendor/dsp" "$ROOT/dsp" \
             "$ROOT/dev" "$ROOT/proc" "$ROOT/sys" "$ROOT/tmp" \
             "$ROOT/vendor" "$ROOT/system" "$ROOT/odm" "$ROOT/product" \
             "$ROOT/.sys_img" "$ROOT/.vnd_img" "$ROOT/.dsp_img"; do
        mountpoint -q "$m" 2>/dev/null && umount "$m" 2>/dev/null || true
        mountpoint -q "$m" 2>/dev/null && umount -l "$m" 2>/dev/null || true
    done
    [ -n "$DSP_LOOP" ] && losetup -d "$DSP_LOOP" 2>/dev/null || true
    # Safe cleanup ONLY of our own copied non-mount directories (NEVER rm -rf $ROOT!)
    rm -rf "$ROOT/apex" "$ROOT/linkerconfig" "$ROOT/data" "$ROOT/mnt" "$ROOT/run-bin" 2>/dev/null || true
    for d in "$ROOT/dev" "$ROOT/proc" "$ROOT/sys" "$ROOT/tmp" \
             "$ROOT/vendor" "$ROOT/system" "$ROOT/odm" "$ROOT/product" "$ROOT/dsp" \
             "$ROOT/.sys_img" "$ROOT/.vnd_img" "$ROOT/.dsp_img" "$ROOT"; do
        rmdir "$d" 2>/dev/null || true
    done
}
trap 'cleanup; exit 130' INT
trap 'cleanup; exit 143' TERM
trap cleanup EXIT

mkdir -p /dev/binderfs
mountpoint -q /dev/binderfs || mount -t binder binder /dev/binderfs
ln -sf /dev/binderfs/binder /dev/binder
ln -sf /dev/binderfs/hwbinder /dev/hwbinder
ln -sf /dev/binderfs/vndbinder /dev/vndbinder

mkdir -p "$ROOT/.sys_img" "$ROOT/.vnd_img" "$ROOT/.dsp_img" "$ROOT/system" "$ROOT/vendor" \
         "$ROOT/odm" "$ROOT/product" "$ROOT/dsp" "$ROOT/dev" "$ROOT/proc" "$ROOT/sys" "$ROOT/tmp" \
         "$ROOT/data/vendor/camera" "$ROOT/mnt/vendor/persist" \
         "$ROOT/apex/com.android.runtime/bin" \
         "$ROOT/apex/com.android.runtime/lib64/bionic" \
         "$ROOT/linkerconfig" "$ROOT/run-bin"
chmod 700 "$ROOT/run-bin"

# Mount super slices strictly read-only (blockdev --setro + ro,loop,noload)
blockdev --setro "$SUPER_DEV" 2>/dev/null || true
mount -o ro,loop,noload,offset="${SUPER_SYS_OFFSET:-1048576}",sizelimit="${SUPER_SYS_SIZE:-6021648384}" "$SUPER_DEV" "$ROOT/.sys_img" 2>/dev/null || \
    mount -o ro,loop,offset="${SUPER_SYS_OFFSET:-1048576}",sizelimit="${SUPER_SYS_SIZE:-6021648384}" "$SUPER_DEV" "$ROOT/.sys_img"
mount -o ro,loop,noload,offset="${SUPER_VND_OFFSET:-6023020544}",sizelimit="${SUPER_VND_SIZE:-1146445824}" "$SUPER_DEV" "$ROOT/.vnd_img" 2>/dev/null || \
    mount -o ro,loop,offset="${SUPER_VND_OFFSET:-6023020544}",sizelimit="${SUPER_VND_SIZE:-1146445824}" "$SUPER_DEV" "$ROOT/.vnd_img"

# Mount dsp strictly read-only via blockdev --setro + ro loop + ro,noload
blockdev --setro "$DSP_DEV" 2>/dev/null || true
DSP_LOOP=$(losetup -r -f --show "$DSP_DEV")
mount -t ext4 -o ro,noload "$DSP_LOOP" "$ROOT/.dsp_img"

mount --bind "$ROOT/.sys_img/system" "$ROOT/system"
mount --bind "$ROOT/.vnd_img" "$ROOT/vendor"
mount --bind "$ROOT/.dsp_img" "$ROOT/vendor/dsp"
mount --bind "$ROOT/.dsp_img" "$ROOT/dsp"
mount --bind /dev "$ROOT/dev"
mount --bind /dev/binderfs "$ROOT/dev/binderfs"
mount --bind /proc "$ROOT/proc"
mount --bind /sys "$ROOT/sys"
mount --bind /tmp "$ROOT/tmp"

cp "$ROOT/system/bin/bootstrap/linker64" "$ROOT/apex/com.android.runtime/bin/linker64"
cp "$ROOT/system/lib64/bootstrap/libc.so" \
   "$ROOT/system/lib64/bootstrap/libdl.so" \
   "$ROOT/system/lib64/bootstrap/libdl_android.so" \
   "$ROOT/system/lib64/bootstrap/libm.so" \
   "$ROOT/apex/com.android.runtime/lib64/bionic/"
cp /usr/bin/camx-bridge "$ROOT/run-bin/camx-bridge"
cp /usr/lib/libcamx_shim.so "$ROOT/run-bin/libcamx_shim.so"
chmod 755 "$ROOT/run-bin/camx-bridge" "$ROOT/run-bin/libcamx_shim.so"

cat > "$ROOT/linkerconfig/ld.config.txt" << "LDCONF"
dir.default = /run-bin
dir.system = /system/bin
dir.vendor = /vendor/bin
[default]
additional.namespaces = system
namespace.default.isolated = false
namespace.default.search.paths = /vendor/lib64:/vendor/lib64/hw:/vendor/lib64/camera:/system/lib64:/system/lib64/bootstrap:/apex/com.android.runtime/lib64/bionic
namespace.default.links = system
namespace.default.link.system.allow_all_shared_libs = true
namespace.system.isolated = false
namespace.system.search.paths = /system/lib64:/system/lib64/bootstrap:/vendor/lib64:/vendor/lib64/hw:/vendor/lib64/camera:/apex/com.android.runtime/lib64/bionic
[system]
namespace.default.isolated = false
namespace.default.search.paths = /system/lib64:/system/lib64/bootstrap:/vendor/lib64:/vendor/lib64/hw:/vendor/lib64/camera:/apex/com.android.runtime/lib64/bionic
[vendor]
namespace.default.isolated = false
namespace.default.search.paths = /vendor/lib64:/vendor/lib64/hw:/vendor/lib64/camera:/system/lib64:/system/lib64/bootstrap:/apex/com.android.runtime/lib64/bionic
LDCONF

ENV_LIBS="LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/hw:/vendor/lib64/camera:/system/lib64:/system/lib64/bootstrap:/apex/com.android.runtime/lib64/bionic"
ADSP_PATH="ADSP_LIBRARY_PATH=/vendor/lib/rfsa/adsp;/vendor/dsp/cdsp;/vendor/dsp/adsp;/system/lib/rfsa/adsp;/dsp"

run_chroot_env() {
    if [ -n "${CAMX_DEBUG:-}" ]; then
        env -i "CAMX_DEBUG=${CAMX_DEBUG}" "$@"
    else
        env -i "$@"
    fi
}

if [ "${1:-}" = "--capture" ] || [ "${1:-}" = "--stream" ]; then
    if [ "${1:-}" = "--stream" ] && [ ! -e /dev/video20 ]; then
        modprobe v4l2loopback 2>/dev/null || true
    fi
    HWS_LOG="/dev/null"
    ALLOC_LOG="/dev/null"
    if [ -n "${CAMX_DEBUG:-}" ]; then
        mkdir -p "$PRIV_LOG" && chmod 700 "$PRIV_LOG"
        HWS_LOG="$PRIV_LOG/hws.log"
        ALLOC_LOG="$PRIV_LOG/alloc.log"
    fi
    run_chroot_env LD_PRELOAD=/run-bin/libcamx_shim.so PATH=/system/bin:/vendor/bin "$ENV_LIBS" \
        /usr/sbin/chroot "$ROOT" /system/bin/hwservicemanager >"$HWS_LOG" 2>&1 &
    HWS_PID=$!
    sleep 0.5
    run_chroot_env LD_PRELOAD=/run-bin/libcamx_shim.so PATH=/system/bin:/vendor/bin "$ENV_LIBS" \
        /usr/sbin/chroot "$ROOT" /vendor/bin/hw/vendor.qti.hardware.display.allocator-service >"$ALLOC_LOG" 2>&1 &
    ALLOC_PID=$!
    sleep 0.5
fi

if [ "${1:-}" = "--capture" ]; then
    CAM_ID="${2:-0}"
    HOST_OUT="${3:-/tmp/camx_photo.jpg}"
    CAP_W="${4:-1920}"
    CAP_H="${5:-1080}"
    if [ -L "$HOST_OUT" ]; then
        echo "ERROR: Refusing to overwrite symlink output path: $HOST_OUT" >&2
        exit 1
    fi
    if [ -d "$HOST_OUT" ]; then
        echo "ERROR: Output path is a directory: $HOST_OUT" >&2
        exit 1
    fi
    OUT_DIR=$(dirname "$HOST_OUT")
    [ -d "$OUT_DIR" ] || { echo "ERROR: Output directory does not exist: $OUT_DIR" >&2; exit 1; }
    rm -f "$ROOT/run-bin/capture.jpg"
    timeout "${CAMX_TIMEOUT:-30}" sh -c '
        if [ -n "${CAMX_DEBUG:-}" ]; then
            exec env -i "CAMX_DEBUG=${CAMX_DEBUG}" "$1" LD_PRELOAD=/run-bin/libcamx_shim.so PATH=/system/bin:/vendor/bin "$2" \
                /usr/sbin/chroot "$3" /run-bin/camx-bridge --capture "$4" /run-bin/capture.jpg "$5" "$6"
        else
            exec env -i "$1" LD_PRELOAD=/run-bin/libcamx_shim.so PATH=/system/bin:/vendor/bin "$2" \
                /usr/sbin/chroot "$3" /run-bin/camx-bridge --capture "$4" /run-bin/capture.jpg "$5" "$6"
        fi
    ' _ "$ADSP_PATH" "$ENV_LIBS" "$ROOT" "$CAM_ID" "$CAP_W" "$CAP_H"
    TMP_OUT=$(mktemp "${OUT_DIR}/.m23xq-cam.XXXXXX")
    if ! install -m 644 "$ROOT/run-bin/capture.jpg" "$TMP_OUT" || [ -L "$HOST_OUT" ] || ! mv -fT "$TMP_OUT" "$HOST_OUT"; then
        rm -f "$TMP_OUT"
        echo "ERROR: Failed to save captured JPEG to $HOST_OUT" >&2
        exit 1
    fi
elif [ "${1:-}" = "--stream" ] && [ -z "${CAMX_TIMEOUT:-}" ]; then
    run_chroot_env "$ADSP_PATH" LD_PRELOAD=/run-bin/libcamx_shim.so PATH=/system/bin:/vendor/bin "$ENV_LIBS" \
        /usr/sbin/chroot "$ROOT" /run-bin/camx-bridge "$@"
else
    if [ -n "${CAMX_DEBUG:-}" ]; then
        timeout "${CAMX_TIMEOUT:-30}" env -i "CAMX_DEBUG=${CAMX_DEBUG}" "$ADSP_PATH" LD_PRELOAD=/run-bin/libcamx_shim.so PATH=/system/bin:/vendor/bin "$ENV_LIBS" \
            /usr/sbin/chroot "$ROOT" /run-bin/camx-bridge "$@"
    else
        timeout "${CAMX_TIMEOUT:-30}" env -i "$ADSP_PATH" LD_PRELOAD=/run-bin/libcamx_shim.so PATH=/system/bin:/vendor/bin "$ENV_LIBS" \
            /usr/sbin/chroot "$ROOT" /run-bin/camx-bridge "$@"
    fi
fi
