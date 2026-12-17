# Unofficial Linux + Docker Server Port for Samsung Galaxy Buddy2 (`SM-M236L` / `m23xq`)

> **Disclaimer:** This is an **unofficial community port** built on Alpine Linux 3.21 (`aarch64`) + downstream Samsung 4.19 kernel, inspired by postmarketOS conventions. It is **not** an official postmarketOS project or release.
>
> **Device support status:** Verified live **only on Samsung Galaxy Buddy2 (`SM-M236L`, Korea LG U+ variant)**. Other `m23xq` variants such as Galaxy M23 5G (`SM-M236B`) are **UNTESTED** — do **not** flash them without first verifying your own PIT/partition table (`PARTNAME`), stock `boot.img` headers, and `super` LP offsets.
>
> **Security posture:** This port targets a dedicated headless/local-LAN Linux server using Samsung's **end-of-life Linux 4.19** downstream kernel with **SELinux disabled** for container/hardware compatibility. Keep it behind a firewall/VPN rather than exposed directly to the public internet.

Turn a bootloader-unlocked Samsung Galaxy Buddy2 (`SM-M236L`) into a **Docker Engine + Docker Compose Linux server** with **Wi-Fi, 5G/LTE ModemManager (data & SMS), Bluetooth 5.0, Internal Audio, On-Demand Hardware-ISP Camera (JPEG + V4L2 webcam stream at 0 MiB idle RAM), 2 GiB LZ4 ZRAM, and a 66 KB native DRM/KMS touchscreen terminal**.

> **Zero proprietary binaries are redistributed in this repository.** Every Qualcomm/Samsung firmware blob and Android Camera HAL library stays on your own device and is extracted or mounted strictly read-only locally.

> **Using an AI coding agent to reproduce or adapt this port?** Point your agent directly at [`AGENTS.md`](./AGENTS.md).

---

## Verified Hardware & Software Matrix (`SM-M236L`)

Tested live on **Samsung Galaxy Buddy2 (`SM-M236L`, 4 GiB RAM / 128 GiB UFS)** running custom downstream kernel `4.19.325-pmos-m23xq` + Alpine Linux 3.21 `aarch64` + OpenRC:

| Subsystem | Status | Implementation |
|---|---|---|
| **Root Storage** | Working (105.2 GiB `ext4`) | Stage 1 boot on `PARTNAME=cache` (`super` and `userdata` untouched), Stage 2 atomic-label migration to `PARTNAME=userdata` (~99.4 GiB free) with automatic `cache` fallback |
| **Docker Engine & Compose** | Working | Docker `27.3.1` + Compose `v2.31.0` + `containerd 2.0` + `crun 1.20` + `overlay2` + `iptables-legacy` (Android `schedtune` cgroup unmounted cleanly) |
| **Memory & ZRAM** | Working | ~`3.05 GiB` available RAM at idle + `2 GiB` LZ4 compressed ZRAM swap (`/dev/zram0`) |
| **USB Networking & SSH** | Working | USB ConfigFS NCM gadget (`172.16.42.1/24` + `unudhcpd` + key-only `sshd`); host static IP fallback `172.16.42.2/24` |
| **Wi-Fi (2.4 GHz / 5 GHz)** | Working | Qualcomm WCN3991 (`qcacld-3.0`) + `qrtr-ns`/`pd-mapper`/`tqftpserv`/`rmtfs -P -r` + custom QMI `wlfw-bdf-loader` + `wpa_supplicant` + `dhcpcd` + NTP |
| **Modem (5G NR / LTE Data & SMS)** | Working | `ModemManager` (`qcom-soc`, `qrtr0` + `rmnet_ipa0` + `CONFIG_RMNET=y` MUX) + SIM hot-swap + `m23xq-lte` CLI helper |
| **Bluetooth 5.0** | Working | WCN3991 UART HCI (`wcn3991-bt-attach`) + BlueZ (`hci0`) + restored upstream Linux 4.19.325 `net/bluetooth/hci_sock.c` |
| **Internal Audio (Speaker & Mic)** | Working | `PROJECT_NAME=m23xq` (`tfa98xx` speaker amp + `wcd938x` codec + ADSP), ALSA playback & capture verified |
| **Camera (5 Sensors, HW ISP)** | Working (**0 MiB idle RAM**) | On-demand Bionic Camera HAL3 + Gralloc1 bridge (`camx-bridge` + `libcamx_shim.so`, Apache-2.0) running in an ephemeral read-only `super`/`dsp` chroot (filesystem view, not a security sandbox): **1920×1080 HW-ISP JPEG capture** AND **live V4L2 webcam streaming** via `v4l2loopback` (`/dev/video20`) |
| **On-Screen Terminal & Touch Input** | Working (~11 MiB VmRSS incl. shadow FB + 10.4 MiB DRM FB) | Native DRM/KMS 1080×2408 terminal (`m23xq-term`) with notch/corner-safe status bar (LAN/NET status, IP, clock, battery, `[OFF]`), flicker-free shadow backbuffer + partial dirty-key redraw, Korean 2-Bulsik (`한/영`) + English + symbol touch keyboard, UTF-8/TrueColor TUI support (DECCKM, BCE, tested with Claude Code), Power-key sleep/wake, Volume brightness, and USB/BT keyboard support (zero Mesa/Wayland/X11). Defaults to `/bin/login`; opt-in non-root auto-login available via `/etc/conf.d/m23xq-term`. |

---

## Repository Layout

```text
.
├── AGENTS.md                        # Complete AI-agent porting & troubleshooting handbook
├── LICENSE                          # GNU GPL v2.0-only (default repository license)
├── LICENSES/
│   ├── GPL-2.0-only.txt
│   └── Apache-2.0.txt               # Applies to src/camx_bridge.c and src/libcamx_shim.c
├── kernel/
│   ├── Dockerfile.kbuild            # Ubuntu 24.04 Clang-17 / LLVM-17 ARM64 kernel builder
│   ├── build_kernel.sh              # Merged defconfig + PROJECT_NAME=m23xq builder
│   ├── pmos-docker.fragment         # Linux + Docker + Audio + BT + RMNET Kconfig
│   └── patches/
│       └── 0001-m23xq-bluetooth-hci-sock-and-qca-guard.patch
├── boot/
│   ├── initramfs_init.sh            # USB NCM gadget + unudhcpd + PARTNAME/LABEL=pmOS_root boot
│   ├── mkbootimg_v2.py              # Android Boot Image v2 packer (--from-stock supported)
│   ├── compare_boot.py              # Strict --verify header validator against stock boot.img
│   ├── pack_and_verify.sh           # Builds Stage 1 + boot.img + Odin .tar.md5 packages
│   └── build_stage1_rootfs.sh       # Builds 196 MiB Stage 1 ext4 rootfs image (key-only SSH)
├── src/
│   ├── wlfw_bdf_loader.c            # QMI WLFW BDF/CAL loader for WCN3991 Wi-Fi (GPL-2.0-only)
│   ├── wcn3991_bt_attach.c          # WCN3991 UART firmware/NVM loader + HCI_UART_H4 (GPL-2.0-only)
│   ├── camx_bridge.c                # Freestanding Bionic Camera HAL3 + Gralloc1 bridge (Apache-2.0)
│   ├── libcamx_shim.c               # Bionic LD_PRELOAD property + HIDL fast-fail shim (Apache-2.0)
│   ├── m23xq_term/                  # Modular native DRM/KMS touchscreen terminal (GPL-2.0-only)
│   └── font8x16.h                   # Linux kernel lib/fonts/font_8x16.c (GPL-2.0-only)
├── scripts/
│   ├── build-unifont-table.py       # Generates optional GNU Unifont BMP bitmap table for m23xq-term
│   ├── extract-vendor-firmware.sh   # Extracts blobs strictly RO from YOUR device's super & efs
│   ├── m23xq-cam.sh                 # On-demand CamX capture & v4l2loopback stream wrapper
│   ├── m23xq-lte.sh                 # ModemManager 5G/LTE data & SMS helper
│   └── stage2-migrate.sh            # Safe Stage 1 (cache) -> Stage 2 (userdata) migration
└── openrc/                          # OpenRC init.d, conf.d, udev rules, modprobe, Docker daemon.json
```

---

## Step-by-Step Build & Installation Guide

> **WARNING:**
> - **Unlocking the bootloader wipes (factory-resets) all Android user data** and **permanently trips Samsung's Knox warranty bit (`0x1`)**, irreversibly disabling Knox-dependent features (Samsung Pay, Secure Folder, etc.).
> - **NEVER relock the bootloader** while custom `boot`/`cache`/`userdata` images are installed — doing so will cause an unbootable AVB/Knox verification failure.
> - **Stage 1 overwrites `PARTNAME=cache` and `boot`** (back up `cache` first if you wish to preserve it); Android `super` and `userdata` stay untouched until Stage 2.
> - **Never write to `efs`, `sec_efs`, `modemst1/2`, `fsc`, `fsg`, `BL`, `CP`, or `PIT`.** Always back up your stock `boot.img` first.
> - **NEVER upload or share built rootfs `.img` or `.tar.md5` files** (they contain your SSH `authorized_keys`, password hash, and local vendor firmware).

### Prerequisites
- Bootloader-unlocked **Samsung Galaxy Buddy2 (`SM-M236L`)** *(other `m23xq` variants such as `SM-M236B` are untested — verify PIT/headers/offsets before attempting)*
- Your own device's backed-up stock `boot.img` placed at `backup/stock-boot.img` (e.g., `mkdir -p backup` then extract from your exact stock Samsung `AP_*.tar.md5` via `tar -xf AP_*.tar.md5 boot.img.lz4 && lz4 -d boot.img.lz4 backup/stock-boot.img && rm -f boot.img.lz4`, or dump from a rooted device via `adb shell su -c 'dd if=/dev/block/by-name/boot' > backup/stock-boot.img`), and its unpacked stock DTB extracted with:
  ```bash
  mkdir -p backup/unpacked
  python3 boot/mkbootimg_v2.py --from-stock backup/stock-boot.img --extract-dtb backup/unpacked/dtb
  ```
- Pinned downstream kernel source tree:
  - [`samsung-sm7225/android_kernel_samsung_sm7225`](https://github.com/samsung-sm7225/android_kernel_samsung_sm7225) — branch `lineage-23.2`, pinned commit **`1eb7971b326a348b8c810a01714fa2c91f6d7819`**
- Host Linux/WSL2 machine with Docker (`linux/arm64` binfmt support) and Odin / Heimdall

### Step 1: Build Custom Kernel & `v4l2loopback.ko`
1. Build the kernel toolchain container:
   ```bash
   docker build -t m23xq-kbuild -f kernel/Dockerfile.kbuild kernel/
   ```
2. Fetch the exact pinned kernel commit and apply the Bluetooth patch:
   ```bash
   mkdir -p src/kernel-sm7225 && git -C src/kernel-sm7225 init
   git -C src/kernel-sm7225 remote add origin https://github.com/samsung-sm7225/android_kernel_samsung_sm7225.git
   git -C src/kernel-sm7225 fetch --depth 1 origin 1eb7971b326a348b8c810a01714fa2c91f6d7819
   git -C src/kernel-sm7225 checkout FETCH_HEAD
   git -C src/kernel-sm7225 apply "$(pwd)/kernel/patches/0001-m23xq-bluetooth-hci-sock-and-qca-guard.patch"
   ```
3. Compile the kernel (`PROJECT_NAME=m23xq` is enforced inside `kernel/build_kernel.sh`):
   ```bash
   mkdir -p out/kernel
   docker run --rm \
     -v "$(pwd)/src/kernel-sm7225:/src" \
     -v "$(pwd)/out/kernel:/out" \
     -v "$(pwd)/kernel:/build:ro" \
     m23xq-kbuild /build/build_kernel.sh
   ```
4. Build `v4l2loopback.ko` (`v0.13.2`, pinned commit `2d44c2f3a33844dfd9928dc536288283289bbc34`) against `out/kernel`:
   ```bash
   mkdir -p src/v4l2loopback && git -C src/v4l2loopback init
   git -C src/v4l2loopback remote add origin https://github.com/umlaeute/v4l2loopback.git
   git -C src/v4l2loopback fetch --depth 1 origin 2d44c2f3a33844dfd9928dc536288283289bbc34
   git -C src/v4l2loopback checkout FETCH_HEAD
   docker run --rm \
     -v "$(pwd)/src/kernel-sm7225:/src" \
     -v "$(pwd)/out/kernel:/out" \
     -v "$(pwd)/src/v4l2loopback:/v4l2loopback" \
     m23xq-kbuild bash -c '
       make -C /src O=/out M=/v4l2loopback ARCH=arm64 SUBARCH=arm64 CC=clang LLVM=1 LLVM_IAS=1 modules &&
       llvm-strip --strip-debug /v4l2loopback/v4l2loopback.ko -o /out/v4l2loopback.ko
     '
   ```

### Step 2: Build & Flash Stage 1 (`PARTNAME=cache`)
1. Generate a fresh SSH keypair and set a strong password (`>= 8` chars) for `user` (SSH is **key-only** and **root SSH login is disabled** by default; `PMOS_PASSWORD` is used for `sudo` and `/bin/login` on the local console; `root` password stays locked unless `PMOS_ROOT_PASSWORD` is also set):
   ```bash
   ssh-keygen -t ed25519 -f ssh_key -N ""
   read -rsp "Enter strong password for user (>= 8 chars): " PMOS_PASSWORD && echo
   export PMOS_PASSWORD
   ./boot/pack_and_verify.sh
   ```
   This builds `out/initramfs.cpio.gz`, `out/stage1-cache-pmos_root.img`, `out/stage1-cache-pmos_root.tar.md5` (`cache.img`), `out/pmos-m23xq-boot.img`, `out/pmos-m23xq-boot.tar.md5` (`boot.img`), and an Odin-ready stock recovery archive `out/stock-boot-recovery.tar.md5`, and runs strict header verification (`boot/compare_boot.py --verify`) against `backup/stock-boot.img`.
2. **Flash Stage 1 (overwrites `cache` and `boot`; Android `super` and `userdata` stay untouched):**
   - **Odin (Windows):** Confirm against your device PIT that `boot.img` maps to `BOOT` and `cache.img` maps to `CACHE`. Load `pmos-m23xq-boot.tar.md5` in **AP** and `stage1-cache-pmos_root.tar.md5` in **CSC** (or flash one at a time in **AP**). **Uncheck `Auto Reboot`, NEVER check `Re-Partition` or `NAND Erase`.** Reboot manually (VolDown+Power 7s) once PASS appears.
   - **Heimdall (Linux):** Verify partition names with `heimdall print-pit`, then:
     ```bash
     heimdall flash --BOOT out/pmos-m23xq-boot.img --CACHE out/stage1-cache-pmos_root.img
     ```
   - **Recovery (Stage 1):** Odin cannot flash raw `.img` files — it requires a `.tar`/`.tar.md5` archive containing `boot.img`. If Stage 1 fails to boot, enter Download Mode (`VolUp + VolDown + USB`) and flash `out/stock-boot-recovery.tar.md5` in Odin's **AP** slot (or `heimdall flash --BOOT backup/stock-boot.img`).
3. Connect over USB NCM (`unudhcpd` assigns `172.16.42.2/24`; if your host OS does not run DHCP on USB NCM, manually assign static IP `172.16.42.2/24`):
   ```bash
   ssh -i ssh_key user@172.16.42.1
   ```

### Step 3: Build, Copy, & Install Qualcomm Daemons, C Utilities, and Local Firmware
1. **Build the pinned Qualcomm QMI userspace daemons and C helpers on your host** (in an `alpine:3.21` `linux/arm64` container — full copy-paste commands in [`AGENTS.md`](./AGENTS.md#41-wi-fi-qualcomm-wcn3991--qcacld-30)):
   - [`linux-msm/qrtr`](https://github.com/linux-msm/qrtr) @ `6d950d26e50d9ea3607510308fdd653bccc54400` (`-Dqrtr-ns=enabled`) → `qrtr-ns`, `qrtr-cfg`, `libqrtr.so`
   - [`linux-msm/pd-mapper`](https://github.com/linux-msm/pd-mapper) @ `34ae9570a7ab70850c84ba65bcc6994a73eabc79` → `pd-mapper`
   - [`linux-msm/tqftpserv`](https://github.com/linux-msm/tqftpserv) @ `eb4b9a04ff92d2753ededf32cc3b6ed287f6e29b` → `tqftpserv`
   - [`linux-msm/rmtfs`](https://github.com/linux-msm/rmtfs) @ `b30a3eb38f9af283f18dbd3c7755653efc52c094` → `rmtfs`
   - Repository C helpers: `wlfw-bdf-loader`, `wcn3991-bt-attach`, `m23xq-term`, and (with your device's `/system/lib64` Bionic libs) `camx-bridge` + `libcamx_shim.so`
2. **Copy the built artifacts and `openrc/` configs from your host to the phone over USB SSH** (packing `out/arm64-stage/usr` into a tarball preserves shared-library symlinks like `libqrtr.so*` and avoids non-TTY `sudo` pipes):
   ```bash
   # On your host machine:
   ssh -i ssh_key user@172.16.42.1 'mkdir -p ~/m23xq-deploy'
   tar -C out/arm64-stage --owner=0 --group=0 -cf out/arm64-stage/qcom-usr.tar usr
   scp -i ssh_key -r openrc out/kernel/v4l2loopback.ko \
     out/arm64-stage/qcom-usr.tar \
     out/arm64-stage/wlfw-bdf-loader out/arm64-stage/wcn3991-bt-attach \
     out/arm64-stage/m23xq-term out/arm64-stage/camx-bridge out/arm64-stage/libcamx_shim.so \
     user@172.16.42.1:~/m23xq-deploy/
   # Optional (for Hangul/Unicode glyphs in m23xq-term; generate via scripts/build-unifont-table.py):
   [ -f out/arm64-stage/unifont_bmp.bin ] && scp -i ssh_key out/arm64-stage/unifont_bmp.bin user@172.16.42.1:~/m23xq-deploy/
   ```
   *(Where `out/arm64-stage/` holds the compiled `usr/` tree from the Alpine arm64 build container plus `wlfw-bdf-loader`, `wcn3991-bt-attach`, `m23xq-term`, `camx-bridge`, and `libcamx_shim.so` — see [`AGENTS.md`](./AGENTS.md#4-subsystem-bring-up-playbook--pitfalls).)*
3. **Install Qualcomm daemons, standalone helpers, & extract firmware strictly read-only on your device** (run inside an interactive SSH session so password-protected `sudo` has a TTY; EFS uses `blockdev --setro` + read-only loop + `ro,noload`):
   ```bash
   # On the phone (ssh -i ssh_key user@172.16.42.1):
   cd ~/m23xq-deploy
   sudo tar -C / -oxf qcom-usr.tar
   sudo install -Dm755 -o 0 -g 0 wlfw-bdf-loader /usr/bin/wlfw-bdf-loader
   sudo install -Dm755 -o 0 -g 0 wcn3991-bt-attach /usr/bin/wcn3991-bt-attach
   sudo install -Dm755 -o 0 -g 0 m23xq-term /usr/local/bin/m23xq-term
   sudo install -Dm755 -o 0 -g 0 openrc/init.d/m23xq-term /etc/init.d/m23xq-term
   [ -f /etc/conf.d/m23xq-term ] || sudo install -Dm644 -o 0 -g 0 openrc/conf.d/m23xq-term /etc/conf.d/m23xq-term
   # Optional: install GNU Unifont BMP table for Hangul/Unicode glyphs (generated via scripts/build-unifont-table.py)
   [ -f unifont_bmp.bin ] && sudo install -Dm644 -o 0 -g 0 unifont_bmp.bin /usr/share/m23xq-term/unifont_bmp.bin
   sudo install -Dm755 -o 0 -g 0 camx-bridge /usr/bin/camx-bridge
   sudo install -Dm755 -o 0 -g 0 libcamx_shim.so /usr/lib/libcamx_shim.so
   sudo ldconfig 2>/dev/null || true
   sudo /usr/local/bin/extract-vendor-firmware
   ```
4. **Install `v4l2loopback.ko` and configure Wi-Fi credentials**:
   ```bash
   cd ~/m23xq-deploy
   KREL="$(uname -r)"
   sudo install -Dm644 -o 0 -g 0 v4l2loopback.ko "/lib/modules/${KREL}/extra/v4l2loopback.ko"
   sudo depmod -a "$KREL"
   sudo install -Dm600 -o 0 -g 0 openrc/wpa_supplicant.conf.example /etc/wpa_supplicant/wpa_supplicant.conf
   # Edit /etc/wpa_supplicant/wpa_supplicant.conf with your Wi-Fi SSID and PSK BEFORE starting Wi-Fi:
   sudo vi /etc/wpa_supplicant/wpa_supplicant.conf
   ```
5. **Bring up Wi-Fi, wait for IPv4 + NTP clock sync, then install Alpine runtime packages**:
   ```bash
   sudo rc-update add m23xq-wifi default
   sudo rc-update add m23xq-wifi-connect default
   sudo rc-service m23xq-wifi start && sudo rc-service m23xq-wifi-connect start

   # Wait until wlan0 has an IPv4 lease and NTP has synced the clock (required for TLS apk repos)
   ip -4 addr show wlan0 && date -u

   sudo apk add --no-cache alsa-utils bluez dbus modemmanager modemmanager-openrc qmi-utils v4l-utils
   sudo sh -c 'grep -q "after m23xq-wifi" /etc/init.d/modemmanager || sed -i "s/need dbus/need dbus\n\tafter m23xq-wifi/" /etc/init.d/modemmanager'
   sudo rc-update add dbus default
   sudo rc-update add m23xq-bt default
   sudo rc-update add bluetooth default
   sudo rc-update add modemmanager default
   sudo rc-update add m23xq-zram boot
   # Optional: enable on-screen DRM/KMS login console (spawns /bin/login)
   sudo rc-update add m23xq-term default
   ```

### Step 4: Stage 2 — Migrate to `userdata` (~107 GiB) + Install Docker & ZRAM
> **WARNING:** `stage2-migrate` formats `PARTNAME=userdata`, permanently erasing Android user data. It resolves partitions via sysfs `PARTNAME` on internal UFS, verifies model/size/Stage 1 root, asks you to type `ERASE-USERDATA`, formats with temporary `LABEL=pmOS_staging`, pins `userdata`'s `/etc/fstab` to its unique UUID, and only promotes `userdata` to `LABEL=pmOS_root` AFTER the copy and `e2fsck -fn` succeed. Mounted Stage 1 `cache` is left untouched on Linux 4.19 (no raw superblock write underneath a mounted RW filesystem); `initramfs` always prefers `userdata` (`LABEL=pmOS_root`) and automatically falls back to `cache` (`LABEL=pmOS_root` or `LABEL=cache_old`) if `userdata` fails `e2fsck`, fails to mount, or lacks `/sbin/init`. `super` is untouched.
>
> **Returning to Stock Android after Stage 2:** Boot into Download Mode (`VolUp + VolDown + USB`) and flash official Samsung stock firmware for your model (`BL`, `AP`, `CP`, and `CSC` — not `HOME_CSC`) in Odin, which restores stock `boot`, `cache`, and `userdata`. **Samsung rollback protection (Binary/BIT version) rejects older firmware** — always use official stock firmware whose bootloader revision (`BIT`) is equal to or higher than what was previously on the phone.

1. Run migration and reboot (`initramfs` automatically boots `PARTNAME=userdata` by `LABEL=pmOS_root`, no `boot.img` reflash required):
   ```bash
   sudo /usr/local/bin/stage2-migrate
   sudo reboot
   ```
2. After rebooting onto `userdata` (`df -h /` shows ~105 GiB), install Docker Engine, Docker Compose, `crun`, and `iptables-legacy`:
   ```bash
   cd ~/m23xq-deploy
   sudo apk add --no-cache docker docker-cli-compose crun iptables iptables-legacy ip6tables ca-certificates
   for b in iptables iptables-save iptables-restore ip6tables ip6tables-save ip6tables-restore; do
     sudo ln -sf xtables-legacy-multi /usr/sbin/$b
   done
   sudo install -Dm644 openrc/docker/daemon.json /etc/docker/daemon.json

   # Unmount Android-only schedtune cgroup before dockerd starts (see AGENTS.md#46-docker-on-android-419-kernel)
   sudo sh -c '
     if ! grep -q schedtune /etc/init.d/docker; then
       tmpf=$(mktemp /etc/init.d/.docker.XXXXXX)
       awk "/start_pre\(\)/{print; print \"\tumount /sys/fs/cgroup/schedtune 2>/dev/null || true\"; next}1" /etc/init.d/docker > "$tmpf"
       chmod 755 "$tmpf" && mv "$tmpf" /etc/init.d/docker
     fi
   '

   sudo rc-update add containerd default
   sudo rc-update add docker default
   sudo rc-service containerd start && sudo rc-service docker start
   ```
   > **Security note on the `docker` group:** By default, run Docker commands via `sudo docker ...` so `sudo` continues requiring `user`'s password. If you prefer passwordless Docker CLI access, you may explicitly opt in with `sudo addgroup -S docker 2>/dev/null || sudo addgroup docker; sudo addgroup user docker`, **understanding that `docker` group membership is root-equivalent** (any user in `docker` can obtain root via `docker run -v /:/host`).

---

## Daily Usage Cheatsheet

```bash
# Docker (use sudo docker by default; omit sudo only if you opted into the root-equivalent docker group)
sudo docker run --rm alpine:3.21 uname -a
sudo docker compose up -d

# Camera (0 MiB idle RAM when not running)
sudo m23xq-cam --list
sudo m23xq-cam --capture 0 /tmp/rear.jpg             # Rear 50MP sensor -> 1920x1080 HW-ISP JPEG
sudo m23xq-cam --capture 1 /tmp/front.jpg            # Front sensor -> 1920x1080 HW-ISP JPEG
sudo m23xq-cam --stream 0 /dev/video20 640 480       # Live V4L2 webcam stream (for FFmpeg/OpenCV/Docker)

# 5G / LTE Mobile Data & SMS (insert SIM — hot-swap supported; default route uses metric 4000 so Wi-Fi stays preferred)
# Privacy note: redact IMEI and phone numbers before sharing 'status' output online!
sudo m23xq-lte status
sudo m23xq-lte up <your.carrier.apn>
sudo m23xq-lte down
sudo m23xq-lte sms-list
sudo m23xq-lte sms-send <RECIPIENT_NUMBER> "Hello from m23xq"

# On-screen terminal (m23xq-term)
# - Notch/corner-safe top status bar: network status (LAN/OFF by default; NET/OFF with M23XQ_INET_PROBE=1), Wi-Fi IP, clock, battery %, [OFF] sleep
# - Power button / top-right [OFF]: toggle LCD + touch sleep while keeping shell alive
# - Volume Up / Down: adjust backlight brightness
# - Korean 2-Bulsik / English toggle: touch '한/영' key, or USB/BT keyboard Right Alt / Hangul / Shift+Space
# - Full ASCII symbols: tap '123' (and 'SHF' inside '123' for ` { } ? < > ~)
# - Optional auto-login & internet probe settings: edit /etc/conf.d/m23xq-term (see AGENTS.md Section 4.5)
```

---

## Licensing & Attribution

- **Default license ([`LICENSE`](./LICENSE) / [`LICENSES/GPL-2.0-only.txt`](./LICENSES/GPL-2.0-only.txt)):** GNU General Public License v2.0 only (`GPL-2.0-only`), covering all build scripts, OpenRC services, kernel patches, `src/wlfw_bdf_loader.c`, `src/wcn3991_bt_attach.c`, `src/m23xq_term/`, and `src/font8x16.h` (extracted from Linux kernel `lib/fonts/font_8x16.c`).
- **Exception for Android Bionic CamX bridge ([`LICENSES/Apache-2.0.txt`](./LICENSES/Apache-2.0.txt)):** `src/camx_bridge.c` and `src/libcamx_shim.c` are licensed under **Apache-2.0** for compatibility with the AOSP `hardware/libhardware` ABI interface declarations (`Copyright (C) The Android Open Source Project`) that they mirror.
- No Samsung, Qualcomm, or Android proprietary binaries or firmware blobs are included in this repository. Users must extract firmware only from hardware they legally own.
