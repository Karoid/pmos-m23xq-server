/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * WCN3991 UART Bluetooth firmware/NVM downloader and HCI_UART_H4 attach daemon.
 * QCA EDL/TLV protocol constants follow Linux kernel drivers/bluetooth/btqca.h
 * (Copyright (c) 2015 The Linux Foundation, GPL-2.0-only).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define BT_CMD_PWR_CTRL           0xbfad
#define TIOCPMGET                 0x544D
#define TIOCPMPUT                 0x544E

#define N_HCI                     15
#define HCIUARTSETPROTO           _IOW('U', 200, int)
#define HCI_UART_H4               0

#define EDL_PATCH_VER_REQ_CMD     0x19
#define EDL_PATCH_TLV_REQ_CMD     0x1E
#define MAX_SIZE_PER_TLV_SEGMENT  243
#define QCA_WCN3990_POWERON_PULSE 0xFC
#define QCA_BAUDRATE_115200       0
#define QCA_BAUDRATE_3000000      14
#define EDL_TAG_ID_HCI            17
#define EDL_TAG_ID_DEEP_SLEEP     27

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static int set_uart(int fd, speed_t baud, int flow) {
    struct termios ti;
    if (tcgetattr(fd, &ti) < 0) return -1;
    cfmakeraw(&ti);
    ti.c_cflag |= (CLOCAL | CREAD | CS8);
    if (flow) ti.c_cflag |= CRTSCTS;
    else ti.c_cflag &= ~CRTSCTS;
    cfsetospeed(&ti, baud);
    cfsetispeed(&ti, baud);
    if (tcsetattr(fd, TCSANOW, &ti) < 0) return -1;
    return 0;
}

static int read_exact(int fd, uint8_t *buf, size_t n, int timeout_ms) {
    size_t got = 0;
    while (got < n) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int r = poll(&pfd, 1, timeout_ms);
        if (r <= 0) return (r == 0) ? -ETIMEDOUT : -errno;
        ssize_t k = read(fd, buf + got, n - got);
        if (k <= 0) return -EIO;
        got += (size_t)k;
    }
    return 0;
}

/* Read one HCI event packet (0x04, evt, plen, payload[plen]) */
static int read_hci_event(int fd, uint8_t *out, size_t cap, int timeout_ms) {
    uint8_t hdr[3];
    for (int skip = 0; skip < 16; skip++) {
        uint8_t b = 0;
        if (read_exact(fd, &b, 1, timeout_ms) < 0) return -ETIMEDOUT;
        if (b == 0x04) {
            hdr[0] = b;
            if (read_exact(fd, hdr + 1, 2, timeout_ms) < 0) return -ETIMEDOUT;
            uint8_t plen = hdr[2];
            if (3 + (size_t)plen > cap) return -ENOMEM;
            memcpy(out, hdr, 3);
            if (plen && read_exact(fd, out + 3, plen, timeout_ms) < 0) return -ETIMEDOUT;
            return 3 + plen;
        }
    }
    return -EPROTO;
}

static int write_all(int fd, const uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t k = write(fd, buf + off, n - off);
        if (k < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (k == 0) return -EIO;
        off += (size_t)k;
    }
    tcdrain(fd);
    return 0;
}

static int send_tlv_file(int fd, const char *path, int is_nvm, uint8_t baud_code) {
    int f = open(path, O_RDONLY);
    if (f < 0) {
        fprintf(stderr, "Cannot open %s: %s\n", path, strerror(errno));
        return -errno;
    }
    struct stat st;
    if (fstat(f, &st) < 0) {
        int e = errno;
        fprintf(stderr, "fstat %s failed: %s\n", path, strerror(e));
        close(f);
        return -e;
    }
    if (st.st_size <= 0) {
        fprintf(stderr, "Invalid empty firmware file %s\n", path);
        close(f);
        return -EINVAL;
    }
    size_t len = (size_t)st.st_size;
    uint8_t *buf = malloc(len);
    if (!buf) { close(f); return -ENOMEM; }
    size_t got = 0;
    while (got < len) {
        ssize_t r = read(f, buf + got, len - got);
        if (r <= 0) { free(buf); close(f); return -EIO; }
        got += (size_t)r;
    }
    close(f);

    uint8_t dnld_mode = 0;
    if (!is_nvm && len >= 16) {
        /* tlv_type_hdr(4) + tlv_type_patch: download_mode at offset 4+10 = 14 */
        dnld_mode = buf[14];
        printf("PATCH %s (%zu bytes, dnld_mode=%u)\n", path, len, dnld_mode);
    } else if (is_nvm && len > 8) {
        /* Patch NVM tags: handle 0x04 (multi-TLV wrapper) where 0x02 TLV starts at offset 4, tags at offset 8 */
        size_t hdr_off = (buf[0] == 0x04 && buf[4] == 0x02) ? 4 : 0;
        uint32_t tlen = (buf[hdr_off + 1] | (buf[hdr_off + 2] << 8) | (buf[hdr_off + 3] << 16));
        size_t idx = hdr_off + 4;
        while (idx + 12 <= len && (idx - (hdr_off + 4)) < tlen) {
            uint16_t tag_id = buf[idx] | (buf[idx + 1] << 8);
            uint16_t tag_len = buf[idx + 2] | (buf[idx + 3] << 8);
            uint8_t *tdata = buf + idx + 12;
            if (idx + 12 + tag_len > len) break;
            if (tag_id == EDL_TAG_ID_HCI && tag_len >= 3) {
                printf("  NVM tag 17 BEFORE: flags=0x%02x b1=0x%02x baud=%u\n", tdata[0], tdata[1], tdata[2]);
                tdata[0] &= ~0x80; /* Disable IBS for pure H4 */
                tdata[2] = baud_code;
                printf("  NVM tag 17 AFTER:  flags=0x%02x b1=0x%02x baud=%u\n", tdata[0], tdata[1], tdata[2]);
            } else if (tag_id == EDL_TAG_ID_DEEP_SLEEP && tag_len >= 1) {
                printf("  NVM tag 27 BEFORE: flags=0x%02x\n", tdata[0]);
                tdata[0] &= ~0x01; /* Disable deep sleep for H4 */
                printf("  NVM tag 27 AFTER:  flags=0x%02x\n", tdata[0]);
            }
            idx += 12 + tag_len;
        }
        printf("NVM %s (%zu bytes, hdr_off=%zu)\n", path, len, hdr_off);
    }

    size_t off = 0;
    int seg = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > MAX_SIZE_PER_TLV_SEGMENT) chunk = MAX_SIZE_PER_TLV_SEGMENT;
        int is_last = (off + chunk >= len);

        uint8_t pkt[4 + 2 + MAX_SIZE_PER_TLV_SEGMENT];
        pkt[0] = 0x01; /* HCI_COMMAND */
        pkt[1] = 0x00; /* 0xFC00 LE */
        pkt[2] = 0xFC;
        pkt[3] = (uint8_t)(chunk + 2);
        pkt[4] = EDL_PATCH_TLV_REQ_CMD;
        pkt[5] = (uint8_t)chunk;
        memcpy(pkt + 6, buf + off, chunk);

        if (write_all(fd, pkt, 6 + chunk) < 0) {
            free(buf);
            return -EIO;
        }

        int wait_vse = is_last || (dnld_mode == 0 || dnld_mode == 2);
        int wait_cc  = is_last || (dnld_mode == 0 || dnld_mode == 1);
        /* For NVM, every segment gets VSE + CC (dnld_mode == 0) */
        if (is_nvm) { wait_vse = 1; wait_cc = 1; }

        uint8_t ev[260];
        if (wait_vse) {
            int n = read_hci_event(fd, ev, sizeof(ev), 2000);
            if (n < 0) {
                fprintf(stderr, "Timeout waiting VSE on seg %d\n", seg);
                free(buf);
                return n;
            }
            if (ev[1] == 0x0E) {
                /* CC came first, read VSE next */
                wait_cc = 0;
                n = read_hci_event(fd, ev, sizeof(ev), 2000);
                if (n < 0) { free(buf); return n; }
            }
            if (ev[1] == 0xFF && n >= 6 && ev[5] != 0x00) {
                fprintf(stderr, "TLV seg %d error: status=0x%02x\n", seg, ev[5]);
                free(buf);
                return -EIO;
            }
        }
        if (wait_cc) {
            int n = read_hci_event(fd, ev, sizeof(ev), 1000);
            (void)n;
        }
        off += chunk;
        seg++;
    }
    printf("  Downloaded %d segments OK!\n", seg);
    free(buf);
    return 0;
}

int main(int argc, char **argv) {
    const char *tty = (argc >= 2) ? argv[1] : "/dev/ttyHS0";
    const char *patch_fw = "/lib/firmware/qca/crbtfw21.tlv";
    const char *nvm_fw = "/lib/firmware/qca/crnv21.bin";
    int btfd = -1, fd = -1, bt_powered = 0, pm_held = 0, ret = 1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    /* 1. Power cycle WCN3991 Bluetooth via /dev/btpower */
    btfd = open("/dev/btpower", O_RDWR);
    if (btfd < 0) {
        perror("open /dev/btpower");
        return 1;
    }
    ioctl(btfd, BT_CMD_PWR_CTRL, 0);
    usleep(100000);
    if (ioctl(btfd, BT_CMD_PWR_CTRL, 1) < 0) {
        perror("BT_CMD_PWR_CTRL(1)");
        goto cleanup;
    }
    bt_powered = 1;
    usleep(150000);
    printf("BT power ON via /dev/btpower OK\n");

    /* 2. Open UART and clock it ON via TIOCPMGET */
    fd = open(tty, O_RDWR | O_NOCTTY);
    if (fd < 0) {
        perror("open ttyHS0");
        goto cleanup;
    }
    if (ioctl(fd, TIOCPMGET) < 0) {
        perror("TIOCPMGET (non-fatal if unsupported)");
    } else {
        pm_held = 1;
    }
    tcflush(fd, TCIOFLUSH);

    /* 3. Send WCN3990/3991 power-on pulse 0xFC at 115200 with flow control OFF */
    if (set_uart(fd, B115200, 0) < 0) { perror("set_uart 115200"); goto cleanup; }
    uint8_t pulse = QCA_WCN3990_POWERON_PULSE;
    if (write_all(fd, &pulse, 1) < 0) { perror("write_all pulse"); goto cleanup; }
    usleep(150000);
    if (set_uart(fd, B115200, 1) < 0) { perror("set_uart flow on"); goto cleanup; }
    tcflush(fd, TCIOFLUSH);

    /* 4. Query WCN3991 SoC version (EDL_PATCH_VER_REQ_CMD) */
    uint8_t ver_cmd[] = { 0x01, 0x00, 0xFC, 0x01, EDL_PATCH_VER_REQ_CMD };
    if (write_all(fd, ver_cmd, sizeof(ver_cmd)) < 0) { perror("write_all ver_cmd"); ret = 2; goto cleanup; }
    uint8_t ev[260];
    int n = read_hci_event(fd, ev, sizeof(ev), 2000);
    if (n < 0) {
        fprintf(stderr, "No response to EDL_PATCH_VER_REQ_CMD (%d)\n", n);
        ret = 2;
        goto cleanup;
    }
    printf("Ver evt1 (len=%d): ", n);
    for (int i = 0; i < n && i < 20; i++) printf("%02x ", ev[i]);
    printf("\n");
    int n2 = read_hci_event(fd, ev, sizeof(ev), 500);
    if (n2 > 0) {
        printf("Ver evt2 (len=%d): ", n2);
        for (int i = 0; i < n2 && i < 20; i++) printf("%02x ", ev[i]);
        printf("\n");
    }

    /* 5. Switch baudrate to 3000000 (disable flow control during switch) */
    if (set_uart(fd, B115200, 0) < 0) { perror("set_uart pre-baud"); ret = 3; goto cleanup; }
    uint8_t baud_cmd[] = { 0x01, 0x48, 0xFC, 0x01, QCA_BAUDRATE_3000000 };
    if (write_all(fd, baud_cmd, sizeof(baud_cmd)) < 0) { perror("write_all baud_cmd"); ret = 3; goto cleanup; }
    usleep(300000);
    if (set_uart(fd, B3000000, 1) < 0) {
        perror("set_uart B3000000");
        ret = 3;
        goto cleanup;
    }
    tcflush(fd, TCIOFLUSH);
    printf("Switched UART to 3000000 bps OK\n");

    /* 6. Download patch + NVM firmware */
    if (send_tlv_file(fd, patch_fw, 0, QCA_BAUDRATE_3000000) < 0) { ret = 4; goto cleanup; }
    if (send_tlv_file(fd, nvm_fw, 1, QCA_BAUDRATE_3000000) < 0) { ret = 5; goto cleanup; }

    /* 7. Wait 150ms for RAM patch boot, drain any extra event, then HCI Reset */
    usleep(150000);
    tcflush(fd, TCIFLUSH);
    uint8_t reset_cmd[] = { 0x01, 0x03, 0x0C, 0x00 };
    if (write_all(fd, reset_cmd, sizeof(reset_cmd)) < 0) { perror("write_all reset_cmd"); ret = 6; goto cleanup; }
    n = read_hci_event(fd, ev, sizeof(ev), 2000);
    if (n < 0) {
        fprintf(stderr, "HCI_RESET timeout (%d)\n", n);
        ret = 6;
        goto cleanup;
    }
    printf("HCI_RESET response (len=%d): ", n);
    for (int i = 0; i < n; i++) printf("%02x ", ev[i]);
    printf("\n");

    /* 8. Attach standard HCI_UART_H4 line discipline -> hci0 appears! */
    int ldisc = N_HCI;
    if (ioctl(fd, TIOCSETD, &ldisc) < 0) {
        perror("TIOCSETD(N_HCI)");
        ret = 7;
        goto cleanup;
    }
    int proto = HCI_UART_H4;
    if (ioctl(fd, HCIUARTSETPROTO, proto) < 0) {
        perror("HCIUARTSETPROTO(H4)");
        ret = 8;
        goto cleanup;
    }
    printf("Attached HCI_UART_H4 on %s -> hci0 ready! Holding daemon open...\n", tty);
    fflush(stdout);

    sigset_t blk, oldmask;
    sigemptyset(&blk);
    sigaddset(&blk, SIGINT);
    sigaddset(&blk, SIGTERM);
    sigprocmask(SIG_BLOCK, &blk, &oldmask);
    while (!g_stop) sigsuspend(&oldmask);
    sigprocmask(SIG_SETMASK, &oldmask, NULL);
    ret = 0;

cleanup:
    if (fd >= 0) {
        if (pm_held) ioctl(fd, TIOCPMPUT);
        close(fd);
    }
    if (btfd >= 0) {
        if (bt_powered) ioctl(btfd, BT_CMD_PWR_CTRL, 0);
        close(btfd);
    }
    return ret;
}
