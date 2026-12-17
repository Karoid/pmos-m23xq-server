#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
#
# Runs INSIDE alpine:3.21 (linux/arm64) container
# Mounts:
#   /work -> repository root directory
# Required env:
#   PMOS_PASSWORD (>= 8 chars, non-placeholder)
# Required files:
#   /work/ssh_key.pub
# Outputs:
#   /work/out/initramfs.cpio.gz
#   /work/out/stage1-cache-pmos_root.img (196 MiB ext4, LABEL=pmOS_root)
#
# WARNING: Built rootfs images embed your SSH authorized_keys and any local
# firmware you placed in /work/firmware/. NEVER redistribute built .img files!
set -eu

WORK=/work
OUT="$WORK/out"
ROOTFS=$(mktemp -d /tmp/pmos_rootfs.XXXXXX)
INITRD=$(mktemp -d /tmp/pmos_initrd.XXXXXX)
trap 'rm -rf "$ROOTFS" "$INITRD"' EXIT
SSH_PUB_PATH="${SSH_PUB_PATH:-$WORK/ssh_key.pub}"

# Security gate: refuse default/empty passwords or missing SSH key
if [ -z "${PMOS_PASSWORD:-}" ] || [ "${PMOS_PASSWORD}" = "CHANGE_ME_BEFORE_FLASHING" ] || [ "${#PMOS_PASSWORD}" -lt 8 ]; then
    echo "ERROR: PMOS_PASSWORD must be exported (>= 8 chars, non-placeholder)." >&2
    exit 1
fi
if [ -n "${PMOS_ROOT_PASSWORD:-}" ] && { [ "${PMOS_ROOT_PASSWORD}" = "CHANGE_ME_BEFORE_FLASHING" ] || [ "${#PMOS_ROOT_PASSWORD}" -lt 8 ]; }; then
    echo "ERROR: PMOS_ROOT_PASSWORD must be >= 8 chars and non-placeholder (or unset to lock root)." >&2
    exit 1
fi
if [ ! -f "$SSH_PUB_PATH" ]; then
    echo "ERROR: Missing SSH public key ($SSH_PUB_PATH). Generate an SSH keypair before building." >&2
    exit 1
fi

mkdir -p "$OUT" "$ROOTFS" "$INITRD"

echo "=== 1. Configuring Alpine 3.21 + community repos ==="
cat <<'EOF' > /etc/apk/repositories
https://dl-cdn.alpinelinux.org/alpine/v3.21/main
https://dl-cdn.alpinelinux.org/alpine/v3.21/community
EOF
apk update
apk add --no-cache busybox-static cpio gzip e2fsprogs e2fsprogs-extra util-linux tar unudhcpd

echo "=== 2. Building resilient initramfs.cpio.gz ==="
for d in bin sbin usr/bin etc proc sys dev run tmp sysroot lib; do
    mkdir -p "$INITRD/$d"
done
cp /bin/busybox.static "$INITRD/bin/busybox"
chmod 755 "$INITRD/bin/busybox"
cp "$WORK/boot/initramfs_init.sh" "$INITRD/init"
chmod 755 "$INITRD/init"

copy_bin_with_libs() {
    local bin="$1"
    local dst="$2"
    install -Dm755 "$bin" "$INITRD$dst"
    ldd "$bin" 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i ~ /^\//) print $i}' | sort -u | while read -r lib; do
        [ -e "$lib" ] && install -Dm755 "$lib" "$INITRD$lib"
    done
}
copy_bin_with_libs /sbin/blkid /sbin/blkid
copy_bin_with_libs /sbin/e2fsck /sbin/e2fsck
copy_bin_with_libs /usr/bin/unudhcpd /usr/bin/unudhcpd

(
    umask 077
    cd "$INITRD" && find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$OUT/initramfs.cpio.gz"
)
chmod 600 "$OUT/initramfs.cpio.gz"
if [ -n "${OUT_UID:-}" ] && [ -n "${OUT_GID:-}" ]; then
    chown "$OUT_UID:$OUT_GID" "$OUT/initramfs.cpio.gz"
fi
ls -lh "$OUT/initramfs.cpio.gz"

echo "=== 3. Bootstrapping Alpine 3.21 aarch64 Stage 1 rootfs ==="
mkdir -p "$ROOTFS/etc/apk"
cp /etc/apk/repositories "$ROOTFS/etc/apk/repositories"
cp -a /etc/apk/keys "$ROOTFS/etc/apk/"

apk --root "$ROOTFS" --initdb --update-cache add \
    alpine-base openrc eudev eudev-libs xz-libs busybox-openrc \
    openssh sudo shadow bash \
    iproute2 iw wpa_supplicant dhcpcd unudhcpd \
    e2fsprogs e2fsprogs-extra util-linux curl ca-certificates

echo "=== 4. Installing kernel modules & optional local firmware ==="
if [ -d "$WORK/out/kernel/mod_install/lib/modules" ]; then
    mkdir -p "$ROOTFS/lib/modules"
    cp -r "$WORK/out/kernel/mod_install/lib/modules/"* "$ROOTFS/lib/modules/"
    chown -R 0:0 "$ROOTFS/lib/modules"
    chmod -R go-w "$ROOTFS/lib/modules"
fi

mkdir -p "$ROOTFS/lib/firmware/wlan/qca_cld" \
         "$ROOTFS/vendor/firmware/wlan/qca_cld" \
         "$ROOTFS/vendor/etc/wifi" \
         "$ROOTFS/vendor/firmware_mnt" \
         "$ROOTFS/vendor/firmware-modem" \
         "$ROOTFS/mnt/vendor/persist" \
         "$ROOTFS/mnt/userdata"

[ -d "$WORK/firmware/qca_cld" ] && cp -r "$WORK/firmware/qca_cld/." "$ROOTFS/lib/firmware/wlan/qca_cld/" 2>/dev/null || true
[ -d "$WORK/firmware/qca_cld" ] && cp -r "$WORK/firmware/qca_cld/." "$ROOTFS/vendor/firmware/wlan/qca_cld/" 2>/dev/null || true
[ -d "$WORK/firmware/etc_wifi" ] && cp -r "$WORK/firmware/etc_wifi/." "$ROOTFS/vendor/etc/wifi/" 2>/dev/null || true
[ -d "$WORK/firmware/image" ] && cp -r "$WORK/firmware/image/." "$ROOTFS/lib/firmware/" 2>/dev/null || true
chown -R 0:0 "$ROOTFS/lib/firmware" "$ROOTFS/vendor"
chmod -R go-w "$ROOTFS/lib/firmware" "$ROOTFS/vendor"

install -Dm755 "$WORK/scripts/stage2-migrate.sh" "$ROOTFS/usr/local/bin/stage2-migrate"
install -Dm755 "$WORK/scripts/extract-vendor-firmware.sh" "$ROOTFS/usr/local/bin/extract-vendor-firmware"
install -Dm755 "$WORK/scripts/m23xq-cam.sh" "$ROOTFS/usr/local/bin/m23xq-cam"
install -Dm755 "$WORK/scripts/m23xq-lte.sh" "$ROOTFS/usr/local/bin/m23xq-lte"

echo "=== 5. Configuring OS identity, fstab, users, SSH, OpenRC services ==="
cat <<'EOF' > "$ROOTFS/etc/os-release"
NAME="Alpine Linux (m23xq Unofficial Community Port)"
ID=alpine
PRETTY_NAME="Alpine Linux 3.21 (SM-M236L m23xq Community Server)"
VERSION_ID="3.21-m23xq"
HOME_URL="https://alpinelinux.org/"
EOF

echo "m23xq-server" > "$ROOTFS/etc/hostname"
cat <<'EOF' > "$ROOTFS/etc/hosts"
127.0.0.1 localhost m23xq-server
::1       localhost m23xq-server
EOF

cat <<'EOF' > "$ROOTFS/etc/fstab"
LABEL=pmOS_root   /   ext4   rw,noatime   0 1
# apnhlos (/vendor/firmware_mnt), modem (/vendor/firmware-modem), and persist
# (/mnt/vendor/persist, strictly blockdev --setro + losetup -r + ro,noload)
# are resolved dynamically by sysfs PARTNAME in /etc/init.d/m23xq-wifi.
EOF

# Legacy cgroups for Linux 4.19 + Docker compatibility
sed -i 's/^#rc_cgroup_mode=.*/rc_cgroup_mode="legacy"/' "$ROOTFS/etc/rc.conf"
grep -q '^rc_cgroup_mode=' "$ROOTFS/etc/rc.conf" || echo 'rc_cgroup_mode="legacy"' >> "$ROOTFS/etc/rc.conf"

# Prevent dhcpcd (if invoked directly) from assigning 169.254.x.x APIPA or touching USB/Docker/LTE interfaces
if [ -f "$ROOTFS/etc/dhcpcd.conf" ]; then
    grep -q '^noipv4ll$' "$ROOTFS/etc/dhcpcd.conf" || echo 'noipv4ll' >> "$ROOTFS/etc/dhcpcd.conf"
    grep -q '^denyinterfaces veth\*' "$ROOTFS/etc/dhcpcd.conf" || \
        echo 'denyinterfaces veth* docker* br-* ncm* usb* rndis* rmnet* qmapmux*' >> "$ROOTFS/etc/dhcpcd.conf"
fi

# Create user 'user' with password-protected sudo (no NOPASSWD); lock root unless PMOS_ROOT_PASSWORD set
chroot "$ROOTFS" /bin/sh -c '
adduser -D -s /bin/bash user
addgroup user wheel
addgroup user video 2>/dev/null || true
addgroup user audio 2>/dev/null || true
echo "%wheel ALL=(ALL:ALL) ALL" > /etc/sudoers.d/wheel
chmod 440 /etc/sudoers.d/wheel
'
printf 'user:%s\n' "$PMOS_PASSWORD" | chroot "$ROOTFS" chpasswd
if [ -n "${PMOS_ROOT_PASSWORD:-}" ]; then
    printf 'root:%s\n' "$PMOS_ROOT_PASSWORD" | chroot "$ROOTFS" chpasswd
else
    chroot "$ROOTFS" passwd -l root
fi

# Install user's SSH public key (key-only SSH by default; host keys generated on first boot by sshd)
mkdir -p "$ROOTFS/home/user/.ssh"
cp "$SSH_PUB_PATH" "$ROOTFS/home/user/.ssh/authorized_keys"
chmod 700 "$ROOTFS/home/user/.ssh"
chmod 600 "$ROOTFS/home/user/.ssh/authorized_keys"

# Configure UTF-8 + TrueColor defaults for modern TUIs and Korean/Unicode input
cat <<'EOF' > "$ROOTFS/home/user/.profile"
export LANG=C.UTF-8
export LC_ALL=C.UTF-8
export COLORTERM=truecolor
EOF
cat <<'EOF' > "$ROOTFS/home/user/.inputrc"
set input-meta on
set output-meta on
set convert-meta off
EOF
chmod 644 "$ROOTFS/home/user/.profile" "$ROOTFS/home/user/.inputrc"
chroot "$ROOTFS" chown -R user:user /home/user/.ssh /home/user/.profile /home/user/.inputrc

# Hardened SSH defaults: key-only authentication, no root SSH login, no keyboard-interactive
sed -i 's/^#*PermitRootLogin.*/PermitRootLogin no/' "$ROOTFS/etc/ssh/sshd_config"
sed -i 's/^#*PasswordAuthentication.*/PasswordAuthentication no/' "$ROOTFS/etc/ssh/sshd_config"
sed -i 's/^#*KbdInteractiveAuthentication.*/KbdInteractiveAuthentication no/' "$ROOTFS/etc/ssh/sshd_config"
grep -q '^PermitRootLogin ' "$ROOTFS/etc/ssh/sshd_config" || echo 'PermitRootLogin no' >> "$ROOTFS/etc/ssh/sshd_config"
grep -q '^PasswordAuthentication ' "$ROOTFS/etc/ssh/sshd_config" || echo 'PasswordAuthentication no' >> "$ROOTFS/etc/ssh/sshd_config"
grep -q '^KbdInteractiveAuthentication ' "$ROOTFS/etc/ssh/sshd_config" || echo 'KbdInteractiveAuthentication no' >> "$ROOTFS/etc/ssh/sshd_config"

# Install OpenRC services and configs from repository
for svc in pmos-usb-net m23xq-wifi m23xq-wifi-connect m23xq-bt m23xq-term m23xq-zram; do
    install -Dm755 "$WORK/openrc/init.d/$svc" "$ROOTFS/etc/init.d/$svc"
done
install -Dm644 "$WORK/openrc/conf.d/m23xq-term" "$ROOTFS/etc/conf.d/m23xq-term"
install -Dm644 "$WORK/openrc/udev/77-mm-m23xq-ipa.rules" "$ROOTFS/etc/udev/rules.d/77-mm-m23xq-ipa.rules"
install -Dm644 "$WORK/openrc/modprobe.d/v4l2loopback.conf" "$ROOTFS/etc/modprobe.d/v4l2loopback.conf"

# Disable hidden VT gettys on tty1-tty6 so physical USB/BT keyboards never leak input behind m23xq-term
sed -i '/^tty[1-6]:/s/^/#/' "$ROOTFS/etc/inittab"

# Enable core OpenRC runlevels (hardware/optional services enabled after binaries are installed)
chroot "$ROOTFS" /bin/sh -c '
rc-update add devfs sysinit
rc-update add dmesg sysinit
rc-update add udev sysinit
rc-update add udev-trigger sysinit
rc-update add loopback boot
rc-update add hwclock boot
rc-update add modules boot
rc-update add sysctl boot
rc-update add hostname boot
rc-update add bootmisc boot
rc-update add cgroups boot
rc-update add pmos-usb-net default
rc-update add sshd default
rc-update add local default
rc-update add killprocs shutdown
rc-update add savecache shutdown
rc-update add mount-ro shutdown
'

echo "=== 6. Building 196 MiB Stage 1 ext4 image (LABEL=pmOS_root) ==="
du -sh "$ROOTFS"
IMG="$OUT/stage1-cache-pmos_root.img"
rm -f "$IMG"
(
    umask 077
    truncate -s 196M "$IMG"
    mke2fs -t ext4 -L pmOS_root -b 4096 -d "$ROOTFS" -F "$IMG"
)
chmod 600 "$IMG"
if [ -n "${OUT_UID:-}" ] && [ -n "${OUT_GID:-}" ]; then
    chown "$OUT_UID:$OUT_GID" "$IMG"
fi
e2fsck -fn "$IMG"
ls -lh "$IMG"
