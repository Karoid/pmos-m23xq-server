#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Copyright (c) 2026 Karoid
set -euo pipefail

SRC=/src
OUT=/out
FRAG=/build/pmos-docker.fragment
JOBS=${JOBS:-8}

mkdir -p "$OUT"
cd "$OUT"

echo "=== 1. Generating merged defconfig (lito-perf + lito-sec-common + m23xq + pmos-docker) ==="
make -C "$SRC" O="$OUT" ARCH=arm64 SUBARCH=arm64 LOCALVERSION= CC=clang LLVM=1 LLVM_IAS=1 \
    vendor/lito-perf_defconfig

KCONFIG_CONFIG="$OUT/.config" "$SRC/scripts/kconfig/merge_config.sh" -m -O "$OUT" \
    "$OUT/.config" \
    "$SRC/arch/arm64/configs/vendor/samsung/lito-sec-common.config" \
    "$SRC/arch/arm64/configs/vendor/samsung/m23xq.config" \
    "$FRAG"

make -C "$SRC" O="$OUT" ARCH=arm64 SUBARCH=arm64 LOCALVERSION= CC=clang LLVM=1 LLVM_IAS=1 olddefconfig

echo "=== 2. Auditing critical postmarketOS + Docker symbols ==="
python3 - <<'PY'
cfg = {}
for line in open("/out/.config"):
    s = line.strip()
    if s.startswith("CONFIG_") and "=" in s:
        k, v = s.split("=", 1)
        cfg[k] = v
    elif s.startswith("# CONFIG_") and s.endswith(" is not set"):
        cfg[s.split()[1]] = "n"

must_y = [
    "CONFIG_SEC_M23XQ_PROJECT",
    "CONFIG_DEVTMPFS", "CONFIG_DEVTMPFS_MOUNT", "CONFIG_BLK_DEV_INITRD",
    "CONFIG_VT", "CONFIG_VT_CONSOLE", "CONFIG_UNIX98_PTYS",
    "CONFIG_EXT4_FS", "CONFIG_VFAT_FS", "CONFIG_BLK_DEV_LOOP",
    "CONFIG_USB_CONFIGFS", "CONFIG_USB_CONFIGFS_NCM", "CONFIG_USB_CONFIGFS_RNDIS",
    "CONFIG_NAMESPACES", "CONFIG_NET_NS", "CONFIG_PID_NS", "CONFIG_IPC_NS",
    "CONFIG_UTS_NS", "CONFIG_USER_NS", "CONFIG_SYSVIPC", "CONFIG_POSIX_MQUEUE",
    "CONFIG_CGROUPS", "CONFIG_CGROUP_CPUACCT", "CONFIG_CGROUP_DEVICE",
    "CONFIG_CGROUP_FREEZER", "CONFIG_CGROUP_SCHED", "CONFIG_CPUSETS",
    "CONFIG_MEMCG", "CONFIG_CGROUP_PIDS", "CONFIG_CGROUP_NET_PRIO",
    "CONFIG_OVERLAY_FS", "CONFIG_VETH", "CONFIG_BRIDGE", "CONFIG_BRIDGE_NETFILTER",
    "CONFIG_IP_NF_IPTABLES", "CONFIG_IP_NF_FILTER", "CONFIG_IP_NF_NAT",
    "CONFIG_IP_NF_TARGET_MASQUERADE", "CONFIG_NETFILTER_XT_MATCH_ADDRTYPE",
    "CONFIG_NETFILTER_XT_MATCH_CONNTRACK", "CONFIG_SECCOMP", "CONFIG_SECCOMP_FILTER",
    "CONFIG_FHANDLE", "CONFIG_AUTOFS4_FS", "CONFIG_KEYS",
    "CONFIG_QCA_CLD_WLAN", "CONFIG_CHARGER_SM5714", "CONFIG_MUIC_SM5714", "CONFIG_PDIC_SM5714",
    "CONFIG_BT_HCIUART", "CONFIG_BT_HCIUART_QCA", "CONFIG_BT_RFCOMM",
    "CONFIG_ANDROID_BINDER_IPC", "CONFIG_ANDROID_BINDERFS",
    "CONFIG_RMNET",
]
must_n = ["CONFIG_ANDROID_PARANOID_NETWORK", "CONFIG_SECURITY_SELINUX"]

failed = []
for k in must_y:
    if cfg.get(k) not in ("y", "m"):
        failed.append(f"WANT y/m: {k}={cfg.get(k, 'MISSING')}")
for k in must_n:
    if cfg.get(k, "n") != "n":
        failed.append(f"WANT n: {k}={cfg.get(k)}")

# Also verify every symbol explicitly listed in /build/pmos-docker.fragment
frag_checked = 0
for line in open("/build/pmos-docker.fragment"):
    s = line.strip()
    if s.startswith("CONFIG_") and "=" in s:
        k, v = s.split("=", 1)
        frag_checked += 1
        if cfg.get(k, "MISSING") != v:
            failed.append(f"FRAGMENT {k}: want={v} got={cfg.get(k, 'MISSING')}")
    elif s.startswith("# CONFIG_") and s.endswith(" is not set"):
        k = s.split()[1]
        frag_checked += 1
        if cfg.get(k, "n") != "n":
            failed.append(f"FRAGMENT {k}: want=n got={cfg.get(k)}")

if failed:
    print("CONFIG AUDIT FAILED:")
    for f in failed:
        print("  ", f)
    raise SystemExit(1)
print(f"CONFIG AUDIT PASSED: {len(must_y)} required ON, {len(must_n)} required OFF, {frag_checked} fragment symbols verified")
PY

echo "=== 3. Compiling ARM64 Image and modules (-j$JOBS, PROJECT_NAME=m23xq) ==="
rm -rf "$OUT/techpack/audio"
make -C "$SRC" O="$OUT" -j"$JOBS" ARCH=arm64 SUBARCH=arm64 \
    PROJECT_NAME=m23xq LOCALVERSION= \
    CC=clang LLVM=1 LLVM_IAS=1 \
    CROSS_COMPILE=aarch64-linux-gnu- \
    Image modules

echo "=== 4. Installing modules to /out/mod_install ==="
rm -rf "$OUT/mod_install"
make -C "$SRC" O="$OUT" ARCH=arm64 SUBARCH=arm64 \
    PROJECT_NAME=m23xq LOCALVERSION= \
    CC=clang LLVM=1 LLVM_IAS=1 \
    INSTALL_MOD_PATH="$OUT/mod_install" INSTALL_MOD_STRIP=1 \
    modules_install

ls -lh "$OUT/arch/arm64/boot/Image"
cat "$OUT/include/config/kernel.release"
