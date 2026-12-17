# AGENTS.md — AI-Agent Porting & Reproduction Handbook (`SM-M236L` / `m23xq`)

This document is written specifically for **AI coding agents** (and engineers) reproducing this unofficial Alpine Linux 3.21 + Docker server port on **Samsung Galaxy Buddy2 (`SM-M236L`, codename `m23xq`)**, or adapting the same architecture to other **Qualcomm Snapdragon 750G (`SM7225`/`lito`) or Android 4.19 downstream smartphones**.

> **Device Verification Scope:** Tested live **only on `SM-M236L`**. Other `m23xq` variants such as `SM-M236B` are **UNTESTED** — never assume identical partition numbering, stock `boot.img` header fields, or `super` LP offsets without verifying on the target device first.

Follow every invariant and verification gate below strictly — each note documents a real hardware or kernel trap already solved during bring-up.

---

## 1. Non-Negotiable Safety Invariants

1. **NEVER relock the bootloader.**
2. **NEVER write to or format `efs`, `sec_efs`, `modemst1`, `modemst2`, `fsc`, `fsg`, `BL`, `CP`, or `PIT`.**
   - Always run Qualcomm `rmtfs` in **read-only mode (`rmtfs -P -r`)**.
   - **CRITICAL ext4 rule:** On Linux 4.19, plain `mount -o ro` on a dirty `ext4` partition **replays the journal and writes to the block device**. For `efs`, `persist`, and `dsp`, ALWAYS use **`blockdev --setro` + read-only loop (`losetup -r`) + `mount -o ro,noload`**!
3. **Always back up stock `boot.img` before flashing anything**, inherit header fields from the user's own stock image (`boot/mkbootimg_v2.py --from-stock`), and verify with `boot/compare_boot.py --verify` before flashing.
4. **When flashing `boot.img` directly to `PARTNAME=boot` via `dd` over SSH:**
   - Zero-pad the tail of the partition (or verify exact byte length) and **verify SHA-256 readback** of the written prefix before rebooting.
5. **Two-stage bring-up rule:**
   - **Stage 1**: Boot into a small `196 MiB` `ext4` image (`LABEL=pmOS_root`) placed in `PARTNAME=cache`. Keep `super` and `userdata` untouched until USB SSH, Wi-Fi, kernel drivers, and cold reboots are proven stable.
   - **Stage 2**: Only after explicit user confirmation (`stage2-migrate.sh` requires typing `ERASE-USERDATA` and resolves internal UFS devices via sysfs `PARTNAME`), format `userdata` as `ext4` with temporary `LABEL=pmOS_staging`, copy the verified rootfs via a clean `--bind` mount of `/`, pin `userdata`'s `/etc/fstab` to its unique UUID, run `e2fsck -fn` on `userdata`, and ONLY THEN promote `userdata` to `LABEL=pmOS_root` (leaving the mounted RW `cache` untouched on Linux 4.19; optional `e2label <cache> cache_old` can be run after rebooting into `userdata`). `boot/initramfs_init.sh` prefers `userdata` (`LABEL=pmOS_root`) and automatically falls back to `cache` (`LABEL=pmOS_root` or `LABEL=cache_old`) if `userdata` fails `e2fsck`, fails to mount, or lacks `/sbin/init`. Keep `super` untouched if you want the on-demand CamX camera bridge.
6. **NEVER run `rm -rf` on a chroot directory containing bind mounts (`/dev`, `/proc`, `/sys`, `/tmp`).**
   - If `umount` fails by 1 ms on a busy fd, `rm -rf "$ROOT"` traverses into live `/dev` (`devtmpfs`) and unlinks `/dev/null` and `/dev/urandom`, breaking `sshd` until reboot.
   - Always serialize with `flock`, kill rooted PIDs, `umount` (with `-l` fallback), and clean up mountpoints strictly with `rmdir` (see `scripts/m23xq-cam.sh`).
7. **NEVER publish built rootfs images or unredacted device logs:**
   - Built Stage 1 `.img` files embed SSH `authorized_keys` and local vendor firmware.
   - `m23xq-lte status` / `mmcli -m 0` prints IMEI and SIM info; always redact before sharing.

---

## 2. Partition Map Reference (`SM-M236L` Example)

Always resolve partitions dynamically via sysfs `PARTNAME` (`/sys/class/block/*/uevent`) rather than hardcoding `/dev/sdaN`:

| `PARTNAME` | Typical `SM-M236L` Node | Role in This Port | Touch Policy |
|---|---|---|---|
| `modemst1` / `modemst2` | `/dev/sda1`, `/dev/sda2` | Modem EFS NV storage | **READ-ONLY (`rmtfs -P -r`)** |
| `persist` | `/dev/sda5` | Sensor/calibration persist | **STRICTLY READ-ONLY (`blockdev --setro` + `losetup -r` + `ro,noload`)** |
| `efs` | `/dev/sda6` | Factory Wi-Fi MAC (`wifi/.mac.info`), IMEI | **STRICTLY READ-ONLY (`blockdev --setro` + `losetup -r` + `ro,noload`)** |
| `dsp` | `/dev/sda17` | CDSP/ADSP FastRPC (`fastrpc_shell_3`) | **READ-ONLY (`losetup -r` + `ro,noload`)** |
| `apnhlos` | `/dev/sda19` | `/vendor/firmware_mnt` (vfat) | Read-only mount |
| `modem` | `/dev/sda24` | `/vendor/firmware-modem` (vfat) | Read-only mount |
| `boot` | `/dev/sda25` | 96 MiB Android Boot Image v2 | Custom kernel + initramfs + stock DTB |
| `super` | `/dev/sda27` | Android dynamic `system` + `vendor` | **PRESERVED READ-ONLY (`ro,loop,noload`)** |
| `cache` | `/dev/sda30` | 200 MiB Stage 1 rootfs (kept untouched as automatic fallback; optional manual relabel to `cache_old`) | Safe Stage 1 testbed & fallback |
| `dtbo` | `/dev/sda33` | Stock Samsung DTBO overlays | Untouched |
| `userdata` | `/dev/sda34` | ~107.4 GiB Stage 2 rootfs + Docker storage | Formatted in Stage 2 only (with typed confirmation) |

---

## 3. Kernel Build Requirements & Known Traps

- **Pinned upstream kernel source:** `https://github.com/samsung-sm7225/android_kernel_samsung_sm7225.git` (`lineage-23.2` @ commit `1eb7971b326a348b8c810a01714fa2c91f6d7819`).
- Build using `kernel/Dockerfile.kbuild` (Ubuntu 24.04 + Clang 17 + LLVM 17) and `kernel/build_kernel.sh` with mounts `-v <src>:/src -v <out>:/out -v <repo>/kernel:/build:ro`.

Critical kernel requirements:
1. **Audio (`PROJECT_NAME=m23xq` is MANDATORY):**
   - Without `PROJECT_NAME=m23xq`, `techpack/audio/config/` falls back to `tas2562` instead of `lito_m23.conf` (`CONFIG_SND_SOC_TFA98XX=y` / `TFA9878=y`), resulting in zero soundcards.
   - With `PROJECT_NAME=m23xq` + `/vendor/firmware/tfa98xx.cnt`, `card 0: lito-lagoonmtp-snd-card` registers cleanly (`tfa98xx` speaker amp + `wcd938x` codec + ADSP).
   - Verified ALSA mixer routes:
     - Speaker playback: `QUIN_MI2S_RX Audio Mixer MultiMedia1 = 1` → `hw:0,0` (`48000 Hz S16_LE`)
     - Mic capture: `MultiMedia1 Mixer TX_CDC_DMA_TX_3 = 1`, `TX DEC0 MUX = SWR_MIC`, `TX SMIC MUX0 = ADC0`, `TX_CDC_DMA_TX_3 Channels = One`, `TX_AIF1_CAP Mixer DEC0 = 1`, `ADC1_MIXER Switch = 1`, `TX_DEC0 Volume = 92`
2. **Bluetooth (`kernel/patches/0001-m23xq-bluetooth-hci-sock-and-qca-guard.patch`):**
   - Samsung's SM-M236L downstream tree commented out `hci_sock_create`, `hci_sock_release`, `hci_sock_bind`, `hci_sock_ioctl`, and `hci_sock_destruct` in `net/bluetooth/hci_sock.c` (causing an immediate NULL-pointer panic on any `AF_BLUETOOTH` socket). The patch restores upstream Linux 4.19.325 `net/bluetooth/hci_sock.c` and guards `hu->serdev` in `qca_set_baudrate()` in `drivers/bluetooth/hci_qca.c`.
   - Note: Bluetooth attach uses userspace `wcn3991-bt-attach` with `HCI_UART_H4` (not `hci_qca`).
3. **Android Restrictions Disabled & Cellular MUX Enabled:**
   - `# CONFIG_ANDROID_PARANOID_NETWORK is not set`
   - `# CONFIG_SECURITY_SELINUX is not set`
   - `CONFIG_RMNET=y` (enforced in `kernel/pmos-docker.fragment` and `kernel/build_kernel.sh` audit).
4. **Out-of-Tree `v4l2loopback.ko`:**
   - Build upstream `umlaeute/v4l2loopback` (`v0.13.2`, commit `2d44c2f3a33844dfd9928dc536288283289bbc34`) against `out/kernel`, then strip debug symbols (`llvm-strip --strip-debug`).

---

## 4. Subsystem Bring-Up Playbook & Pitfalls

### 4.1 Wi-Fi (Qualcomm WCN3991 / `qcacld-3.0`)
Required open-source Qualcomm QMI userspace daemons (all four pinned and verified to build in `alpine:3.21` `linux/arm64` — note that upstream `linux-msm/qrtr` removed `qrtr-ns` in `3edda0e`, so `qrtr` MUST be pinned to `6d950d26e50d9ea3607510308fdd653bccc54400` and built with `-Dqrtr-ns=enabled`):
- **`qrtr`** @ `6d950d26e50d9ea3607510308fdd653bccc54400` → `/usr/bin/qrtr-ns`, `/usr/bin/qrtr-cfg`, `/usr/lib/libqrtr.so*`
- **`pd-mapper`** @ `34ae9570a7ab70850c84ba65bcc6994a73eabc79` → `/usr/bin/pd-mapper`
- **`tqftpserv`** @ `eb4b9a04ff92d2753ededf32cc3b6ed287f6e29b` → `/usr/bin/tqftpserv`
- **`rmtfs`** @ `b30a3eb38f9af283f18dbd3c7755653efc52c094` → `/usr/bin/rmtfs` (ALWAYS run with `-P -r` read-only!)

Exact tested build script (builds all four Qualcomm daemons + `wlfw-bdf-loader` + `wcn3991-bt-attach` + `m23xq-term` into `out/arm64-stage/`):
```bash
mkdir -p out/arm64-stage
docker run --rm --platform linux/arm64 \
  -v "$(pwd):/work" \
  alpine:3.21 sh -euxc '
    apk add --no-cache git gcc musl-dev meson ninja make pkgconf linux-headers eudev-dev xz-dev libdrm-dev
    mkdir -p /tmp/qcom /work/out/arm64-stage/usr && cd /tmp/qcom

    # 1. qrtr (last commit with qrtr-ns before 3edda0e)
    mkdir qrtr && git -C qrtr init -q
    git -C qrtr remote add origin https://github.com/linux-msm/qrtr.git
    git -C qrtr fetch --depth 1 origin 6d950d26e50d9ea3607510308fdd653bccc54400
    git -C qrtr checkout -q FETCH_HEAD
    meson setup qrtr/build qrtr --prefix=/usr -Dqrtr-ns=enabled
    ninja -C qrtr/build
    ninja -C qrtr/build install
    DESTDIR=/work/out/arm64-stage ninja -C qrtr/build install

    # 2. pd-mapper (requires eudev-dev + xz-dev)
    mkdir pd-mapper && git -C pd-mapper init -q
    git -C pd-mapper remote add origin https://github.com/linux-msm/pd-mapper.git
    git -C pd-mapper fetch --depth 1 origin 34ae9570a7ab70850c84ba65bcc6994a73eabc79
    git -C pd-mapper checkout -q FETCH_HEAD
    make -C pd-mapper prefix=/usr DESTDIR=/work/out/arm64-stage install

    # 3. tqftpserv (requires xz-dev + libqrtr)
    mkdir tqftpserv && git -C tqftpserv init -q
    git -C tqftpserv remote add origin https://github.com/linux-msm/tqftpserv.git
    git -C tqftpserv fetch --depth 1 origin eb4b9a04ff92d2753ededf32cc3b6ed287f6e29b
    git -C tqftpserv checkout -q FETCH_HEAD
    meson setup tqftpserv/build tqftpserv --prefix=/usr
    ninja -C tqftpserv/build
    DESTDIR=/work/out/arm64-stage ninja -C tqftpserv/build install

    # 4. rmtfs (requires eudev-dev + libqrtr)
    mkdir rmtfs && git -C rmtfs init -q
    git -C rmtfs remote add origin https://github.com/linux-msm/rmtfs.git
    git -C rmtfs fetch --depth 1 origin b30a3eb38f9af283f18dbd3c7755653efc52c094
    git -C rmtfs checkout -q FETCH_HEAD
    make -C rmtfs prefix=/usr DESTDIR=/work/out/arm64-stage install

    # 5. Repository C helpers (musl arm64)
    gcc -O2 -Wall -Wextra /work/src/wlfw_bdf_loader.c -lqrtr -o /work/out/arm64-stage/wlfw-bdf-loader
    gcc -O2 -Wall -Wextra /work/src/wcn3991_bt_attach.c -o /work/out/arm64-stage/wcn3991-bt-attach
    gcc -O2 -Wall -Wextra -I/usr/include/libdrm /work/src/m23xq_term/*.c -o /work/out/arm64-stage/m23xq-term
    strip /work/out/arm64-stage/m23xq-term
  '
```

Wi-Fi traps handled by `openrc/init.d/m23xq-wifi` + `src/wlfw_bdf_loader.c`:
1. **Stale `wlanmdsp.mbn` crash loop**: Extract matching `wlanmdsp.mbn` from `super` (`vendor/firmware/wlanmdsp.mbn`) and bind-mount over `/vendor/firmware_mnt/image/wlanmdsp.mbn`.
2. **Missing `WLFW_FW_READY_IND_V01`**: `src/wlfw_bdf_loader.c` connects to QMI WLFW (Service `0x45` / 69), downloads `regdb.bin` + `bdwlan.bin`, and sends `QMI_WLFW_CAL_REPORT_REQ_V01` so `wlan0` initializes with `crash_count = 0`.
3. **60-second MAC timeout**: Read factory MAC strictly read-only from EFS into `/lib/firmware/wlan/qca_cld/wlan_mac.bin`.
4. **DHCP without APIPA fallback**: Invoke `dhcpcd -4 -L -b wlan0`, then sync NTP.
5. **Dynamic `PARTNAME` mounts**: `openrc/init.d/m23xq-wifi` resolves `apnhlos`, `modem`, and `persist` via sysfs `PARTNAME` (zero hardcoded `/dev/sdaN` entries in `/etc/fstab`) and mounts `persist` via `blockdev --setro` + `losetup -r` + `ro,noload`.

### 4.2 Bluetooth 5.0 (Qualcomm WCN3991 UART)
- `src/wcn3991_bt_attach.c` power-cycles `/dev/btpower` (`0xbfad`), calls `TIOCPMGET` (`0x544D`) on `/dev/ttyHS0`, sends `0xFC` power-on pulse, switches baud to 3 Mbps, downloads `crbtfw21.tlv` + `crnv21.bin` (**note**: `crnv21.bin` uses a `0x04` multi-TLV wrapper whose inner tags start at offset `8`, not `4`; patch tag 17 IBS=off/baud=14 and tag 27 deep_sleep=off), sends `HCI_RESET`, and attaches `N_HCI` + `HCI_UART_H4`.
- Compile inside Alpine 3.21 `aarch64`:
  ```bash
  gcc -O2 -Wall -Wextra src/wcn3991_bt_attach.c -o wcn3991-bt-attach
  ```

### 4.3 ModemManager (5G NR / LTE Mobile Data & SMS)
- Downstream 4.19 exposes `rmnet_ipa0` under `/devices/virtual/net/rmnet_ipa0` without `DRIVERS=="ipa"`. Install `openrc/udev/77-mm-m23xq-ipa.rules` (`ID_MM_QCOM_SOC=1`, `ID_MM_PHYSDEV_UID=qcom-soc`, `ID_MM_CANDIDATE=1`, `ID_MM_DEVICE_PROCESS=1`).
- Ensure `/etc/init.d/modemmanager` declares `after m23xq-wifi`.
- Use `scripts/m23xq-lte.sh` (`m23xq-lte up <apn>`) to connect and apply the static IPv4/gateway/DNS returned by the QMI bearer.

### 4.4 On-Demand Bionic Vendor CamX Bridge (0 MiB Idle RAM)
`src/camx_bridge.c` and `src/libcamx_shim.c` (both licensed **Apache-2.0**) + `scripts/m23xq-cam.sh` run the device's own Android 14 `camera.qcom.so` + `gralloc.lito.so` inside an ephemeral read-only chroot of `super` + `dsp` *(note: this chroot provides a clean Android filesystem view, not a security sandbox, as the HAL runs as root with `/dev` access)*:

1. **No Android NDK required**: Copy the 4 Bionic link-time libraries (`libc.so`, `libdl.so`, `libm.so`, `libcamera_metadata.so`) from your own device's read-only `super` (`system/lib64`) into a local gitignored directory `./bionic_libs` (e.g., while booted in Stage 1 over USB SSH, mount `super`'s `system` slice read-only on the phone and `scp` those four `.so` files from `/system/lib64/` to `./bionic_libs/`), then compile freestanding with Clang 17 directly into `out/arm64-stage/`:
   ```bash
   # On the phone (read-only mount of super's system slice to stage the 4 .so files into ~/bionic_libs):
   # SUPER=$(for u in /sys/class/block/sd*/uevent; do grep -q '^PARTNAME=super$' "$u" && sed -n 's/^DEVNAME=//p' "$u"; done | head -n1)
   # sudo blockdev --setro "/dev/$SUPER" 2>/dev/null || true
   # SYS_RO=$(sudo mktemp -d /run/sys_ro.XXXXXX)
   # mkdir -p ~/bionic_libs
   # sudo mount -o ro,loop,noload,offset=1048576,sizelimit=6021648384 "/dev/$SUPER" "$SYS_RO"
   # sudo cp "$SYS_RO/system/lib64/bootstrap/libc.so" "$SYS_RO/system/lib64/bootstrap/libdl.so" \
   #         "$SYS_RO/system/lib64/bootstrap/libm.so" "$SYS_RO/system/lib64/libcamera_metadata.so" ~/bionic_libs/
   # sudo chown "$(id -u):$(id -g)" ~/bionic_libs/*.so
   # sudo umount "$SYS_RO" && sudo rmdir "$SYS_RO"
   #
   # On your host:
   mkdir -p bionic_libs out/arm64-stage
   scp -i ssh_key 'user@172.16.42.1:~/bionic_libs/*.so' ./bionic_libs/

   docker run --rm -v "$(pwd):/work" m23xq-kbuild bash -c '
     clang --target=aarch64-linux-android34 -fuse-ld=lld -ffreestanding -fno-builtin -fPIC -shared -nostdlib \
       -O2 -Wall -Wextra /work/src/libcamx_shim.c -L/work/bionic_libs -lc -ldl -o /work/out/arm64-stage/libcamx_shim.so &&
     clang --target=aarch64-linux-android34 -fuse-ld=lld -ffreestanding -fno-builtin -nostdlib \
       -Wl,-dynamic-linker,/system/bin/bootstrap/linker64 -fPIE -pie \
       -O2 -Wall -Wextra /work/src/camx_bridge.c -L/work/bionic_libs -lc -ldl -lcamera_metadata -o /work/out/arm64-stage/camx-bridge
   '
   ```
2. **Bionic property shim (`libcamx_shim.c`)**: Emulates `__system_property_*` in-process (loading `/vendor/build.prop` and setting `hwservicemanager.ready=true`) so ephemeral `hwservicemanager` + `vendor.qti.hardware.display.allocator-service` register cleanly without CPU spin.
3. **HIDL fast-fail shim (`libcamx_shim.c`)**: Intercepts `_ZN7android8hardware7details21getRawServiceInternal...` and forces `retry=false` for non-allocator/mapper services so CamX never blocks forever waiting on missing Android `ISensorManager`.
4. **Samsung `camera3_stream_t` struct size**: Samsung Android 14 `camera.qcom.so` writes to offsets `+0x58` and `+0x60` (and reads up to `+0x88`) of `camera3_stream_t`, overflowing the 96-byte AOSP base struct. Pad `camera3_stream_t` (`void *reserved[24]`) to >= 256 bytes.
5. **Pipelined request queue + `ANDROID_JPEG_MAX_SIZE`**: Start `frame_number` at `0`, keep a 6-buffer preview ring queued continuously for `CAM-REQ-MGR`, and size the JPEG output ION buffer to at least `ANDROID_JPEG_MAX_SIZE` (`0x70006`, ~6.47–8 MiB).
6. **Super partition offsets**: Inspect your device's `super` LP metadata (`lpdump`) and override `SUPER_SYS_OFFSET`, `SUPER_SYS_SIZE`, `SUPER_VND_OFFSET`, `SUPER_VND_SIZE` if your stock firmware differs from `SM-M236L` Android 14.

### 4.5 Native DRM/KMS Touchscreen Terminal (`m23xq-term`)
- Modular C implementation in `src/m23xq_term/` (`drm_fb.c`, `vt_emu.c`, `status_bar.c`, `ime_kbd.c`, `main.c`, `m23xq_term.h`) using pure Linux DRM/KMS dumb-buffer ioctls (`<drm.h>`, `<drm_mode.h>`) on `/dev/dri/card0` (`DSI-1`, `1080×2408`) — zero Mesa/Wayland/X11 (~66 KB binary, ~11 MiB VmRSS including the 10.4 MiB RAM shadow backbuffer for flicker-free band blitting + 10.4 MiB DRM dumb framebuffer).
- **Notch & rounded-corner safe status bar (`y = 0..102`, `TERM_Y0 = 112`, `66×43` grid on `1080×2408`; proportional fallback on other panel sizes):**
  - Left of teardrop camera notch (`x = 58..388`, inset `58px` from top-left curve): network indicator (`■ LAN` / `■ OFF` via shell-free `getifaddrs()` on `wlan0` by default, or `■ NET` / `■ OFF` when `--inet-probe` is explicitly enabled) + `wlan0` IPv4 address.
  - Center (`x = 388..632`): cleared for the `m23xq` teardrop front-camera cutout (terminal row 0 starts below the cutout at `y = 112`).
  - Right of teardrop notch (`x = 632..1016`, inset `64px` from top-right curve): local `HH:MM` clock + mini battery icon & percentage (`+` when charging, read directly from sysfs) + `[OFF]` screen-sleep button (`x = 892..1016, y = 26..86`).
  - Optional local timezone for status bar clock: `apk add --no-cache tzdata && ln -sf /usr/share/zoneinfo/<Region>/<City> /etc/localtime`.
- **Modern TUI & Unicode / Hangul support (verified with live Claude Code TUI):**
  - Strict RFC 3629 UTF-8 decoding with optional magic-validated **M23U GNU Unifont BMP bitmap table** (`/usr/share/m23xq-term/unifont_bmp.bin`, `2,162,696` bytes with `M23U\x01` header, 57,084 glyphs including all 11,172 Hangul syllables, box-drawing, and block art), falling back cleanly to built-in ASCII `src/font8x16.h` if absent.
  - Generate `unifont_bmp.bin` locally on your host from any GNU Unifont `.hex`/`.hex.gz` file (e.g., Debian/Ubuntu `unifont` package `/usr/share/unifont/unifont.hex`, GPLv2+ with font embedding exception — no binary blob committed to this repo):
    ```bash
    python3 scripts/build-unifont-table.py /usr/share/unifont/unifont.hex out/arm64-stage/unifont_bmp.bin
    # Install on device:
    sudo install -Dm644 -o 0 -g 0 unifont_bmp.bin /usr/share/m23xq-term/unifont_bmp.bin
    ```
  - **Korean 2-Bulsik IME + multi-layer keyboard**: touch keyboard includes a **`한/영`** toggle (`QWERTY` ↔ `두벌식` ↔ symbols); attached USB/BT keyboards toggle Korean/English via **`Right Alt`**, **`Hangul`**, or **`Shift+Space`** (physical keyboards are grabbed exclusively with `EVIOCGRAB` and released cleanly on exit).
  - **TUI emulation**: `TERM=xterm-256color`, `COLORTERM=truecolor`, `LANG=C.UTF-8`, DECCKM application cursor keys (`?1h/l`), BCE (background-color erase), TrueColor (`38;2;r;g;b` and ISO 8613-6 colon syntax `38:2::r:g:b`), 256-color, SGR Dim (`ESC[2m`), VT100 deferred wrap (`DECAWM`), DECSTBM scroll regions (`CSI r`, `CSI S/T/L/M`, `ESC M`), DCS/APC/PM/SOS string discarding, alternate screen (`?1049h/l`), cursor show/hide (`?25h/l`), synchronized output (`?2026h/l`) with automatic 200 ms safety timeout, full VT/keyboard reset + immediate respawn on shell exit (even if background jobs hold the PTY), strict private CSI prefix isolation (`?`, `>`, `<`, `=`), and terminal query responses (`OSC 11;?`, `OSC 10;?`, `CSI c`, `CSI 6 n`).
- **Cold-boot backlight trap**: On first cold-boot `DRM_IOCTL_MODE_SETCRTC`, Samsung's SDE splash-disable callback fires ~170 ms later and resets backlight to `0`. `src/m23xq_term/drm_fb.c` waits 350 ms and re-asserts brightness.
- **Configuration & CLI Options (`/etc/conf.d/m23xq-term` and CLI flags):**

  | Option (`openrc/conf.d/m23xq-term`) | CLI Flag | Default | Purpose & Security Notes |
  |---|---|---|---|
  | `M23XQ_AUTOLOGIN_USER=""` | `--autologin <user>` | Empty (`/bin/login`) | **Opt-in** console auto-login for an existing non-root user (`root` and invalid usernames are strictly rejected with exit code 2 / OpenRC refusal to start; invoked via `su - -- <user>`, with automatic fallback to `/bin/login` after repeated rapid `su` exits, and no implicit env override). **Security warning:** enabling auto-login bypasses password login on the physical screen/keyboard — use **only** on physically trusted personal devices, and remember that `docker` group membership or passwordless `sudo` makes that user root-equivalent. |
  | `M23XQ_INET_PROBE="0"` | `--inet-probe` / `--no-inet-probe` | `"0"` (disabled) | **Privacy-first default:** zero outbound traffic; status bar shows `LAN`/`OFF` purely from local `wlan0` IPv4 via `getifaddrs()`. Set to `"1"` (or pass `--inet-probe`) to enable a 100% non-blocking async 15 s TCP reachability probe (`1.1.1.1:443` / `8.8.8.8:53`, 0 ms event-loop blocking) displaying `NET`/`OFF`. |
  | `M23XQ_FONT_PATH=""` | `--font <path>` | `/usr/share/m23xq-term/unifont_bmp.bin` | Override path to an `M23U`-validated regular-file GNU Unifont BMP bitmap table. |
  | *(CLI only)* | `--render-ppm <in> <out.ppm>` | — | Offline visual QA renderer: feeds `<in>` PTY capture into a virtual `1080×2408` framebuffer and writes `<out.ppm>` (`O_CREAT | O_EXCL | O_NOFOLLOW`, `0600`). |

  Example to opt into console auto-login for `user` and enable the async internet indicator on a personal device:
  ```bash
  sudo sed -i 's/^M23XQ_AUTOLOGIN_USER=.*/M23XQ_AUTOLOGIN_USER="user"/' /etc/conf.d/m23xq-term
  sudo sed -i 's/^M23XQ_INET_PROBE=.*/M23XQ_INET_PROBE="1"/' /etc/conf.d/m23xq-term
  sudo rc-service m23xq-term restart
  ```
- Compile inside Alpine 3.21 `aarch64` (`apk add gcc musl-dev linux-headers libdrm-dev`):
  ```bash
  gcc -O2 -Wall -Wextra -I/usr/include/libdrm src/m23xq_term/*.c -o m23xq-term && strip m23xq-term
  ```

### 4.6 Docker on Android 4.19 Kernel
1. **`loopback` service in `boot` runlevel**: Without `127.0.0.1` up, `containerd` fails fatally on `listen tcp 127.0.0.1:0: bind: cannot assign requested address`.
2. **`iptables-legacy` (`xtables-legacy-multi`)**: Install the separate `iptables-legacy` package alongside `iptables`/`ip6tables`, then symlink `iptables*` and `ip6tables*` to `xtables-legacy-multi` (Alpine 3.21's default `xtables-nft-multi` fails on kernel 4.19).
3. **Android `schedtune` cgroup + `crun`**: Android 4.19's `schedtune` cgroup rejects nested sub-cgroups, causing `runc 1.2` to deadlock silently. Use **`crun`** as `"default-runtime"` in `openrc/docker/daemon.json` and unmount `/sys/fs/cgroup/schedtune` inside `/etc/init.d/docker`'s `start_pre()`:
   ```sh
   start_pre() {
       umount /sys/fs/cgroup/schedtune 2>/dev/null || true
       ...
   }
   ```
4. **RAM accounting note**: On Qualcomm 4.19 kernels, BusyBox `free -m` counts ~430 MiB of reclaimable ION page pool (`KReclaimable - SReclaimable`) under `used`. Always read **`MemAvailable`** in `/proc/meminfo` (or `available` column of `free -m`).

---

## 5. Mandatory Verification Gates (For Agents)

Verify ALL gates after an **unattended cold reboot**:

1. **Rootfs & Storage**: `findmnt /` shows expected device (`PARTNAME=userdata` in Stage 2) with full capacity.
2. **USB & Wi-Fi + NTP**: USB NCM (`172.16.42.1`), `wlan0` IPv4 DHCP lease, `date -u` accurate, `wget --spider` HTTPS succeeds.
3. **Subsystems**: `/sys/bus/msm_subsys/devices/subsys*` shows `adsp`, `cdsp`, `modem` `ONLINE` with `crash_count == 0`.
4. **Audio & Bluetooth**: `/proc/asound/cards` lists card 0; `hciconfig` shows `hci0 UP RUNNING`.
5. **ModemManager**: `mmcli -L` lists Qualcomm `qcom-soc` modem with `qrtr0 (qmi)` and `rmnet_ipa0 (net)`.
6. **Camera & V4L2**: `m23xq-cam --capture 0 /tmp/test.jpg` exits `0` producing a valid `FF D8 ... FF D9` JPEG with zero leftover processes/mounts and ~0 MiB idle RAM delta; `/dev/video20` exists and receives live frames from `--stream`.
7. **On-Screen Terminal**: `m23xq-term` is running, `/sys/class/drm/card0-DSI-1/enabled == enabled`, backlight `> 0`.
8. **Docker & ZRAM**: `docker run --rm alpine:3.21` works, outbound HTTPS inside bridge container works, `docker compose` port publishing (`-p`) works, `cat /proc/swaps` shows `/dev/zram0` active.
