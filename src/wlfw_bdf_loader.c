/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * QMI WLFW (Service 0x45) BDF/RegDB/CAL downloader for Qualcomm WCN3991 Wi-Fi.
 * QMI WLFW v01 service/message/TLV definitions follow the Linux kernel cnss2
 * WLFW QMI v01 protocol interface (GPL-2.0-only).
 */
#include <errno.h>
#include <fcntl.h>
#include <libqrtr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define WLFW_SERVICE_ID_V01          0x45
#define WLFW_SERVICE_VERS_V01        0x01
#define QMI_WLFW_CAP_REQ_V01         0x0024
#define QMI_WLFW_BDF_DOWNLOAD_REQ    0x0025
#define QMI_WLFW_CAL_REPORT_REQ      0x0026
#define QMI_WLFW_MAX_DATA_SIZE_V01   6144

struct __attribute__((packed)) qmi_hdr {
    uint8_t  type;     /* 0x00=REQ, 0x02=RESP, 0x04=IND */
    uint16_t txn_id;
    uint16_t msg_id;
    uint16_t msg_len;
};

static uint8_t *put_tlv(uint8_t *p, uint8_t t, uint16_t l, const void *v) {
    *p++ = t;
    *p++ = l & 0xff;
    *p++ = (l >> 8) & 0xff;
    if (l && v) memcpy(p, v, l);
    return p + l;
}

static int parse_qmi_result(const uint8_t *buf, ssize_t len, uint16_t *res, uint16_t *err) {
    if (len < (ssize_t)sizeof(struct qmi_hdr)) return -1;
    const struct qmi_hdr *h = (const struct qmi_hdr *)buf;
    size_t off = sizeof(*h);
    size_t end = sizeof(*h) + h->msg_len;
    if (end > (size_t)len) end = (size_t)len;
    while (off + 3 <= end) {
        uint8_t t = buf[off];
        uint16_t l = buf[off + 1] | (buf[off + 2] << 8);
        off += 3;
        if (off + l > end) break;
        if (t == 0x02 && l >= 4) {
            *res = buf[off] | (buf[off + 1] << 8);
            *err = buf[off + 2] | (buf[off + 3] << 8);
            return 0;
        }
        off += l;
    }
    return -1;
}

static int qmi_send_recv(int sock, struct sockaddr_qrtr *dst,
                         uint16_t txn_id, uint16_t msg_id,
                         const uint8_t *tlv, uint16_t tlv_len,
                         uint8_t *resp, size_t resp_cap) {
    uint8_t tx[8192];
    if (sizeof(struct qmi_hdr) + tlv_len > sizeof(tx)) return -ENOMEM;
    struct qmi_hdr *h = (struct qmi_hdr *)tx;
    h->type = 0x00;
    h->txn_id = txn_id;
    h->msg_id = msg_id;
    h->msg_len = tlv_len;
    if (tlv_len) memcpy(tx + sizeof(*h), tlv, tlv_len);

    ssize_t n = sendto(sock, tx, sizeof(*h) + tlv_len, 0,
                       (struct sockaddr *)dst, sizeof(*dst));
    if (n < 0) {
        perror("sendto");
        return -errno;
    }

    for (int tries = 0; tries < 8; tries++) {
        struct sockaddr_qrtr src;
        socklen_t sl = sizeof(src);
        ssize_t rn = recvfrom(sock, resp, resp_cap, 0,
                              (struct sockaddr *)&src, &sl);
        if (rn < 0) {
            perror("recvfrom");
            return -errno;
        }
        if (rn >= (ssize_t)sizeof(struct qmi_hdr)) {
            struct qmi_hdr *rh = (struct qmi_hdr *)resp;
            if (rh->type == 0x02 && rh->msg_id == msg_id && rh->txn_id == txn_id) {
                return (int)rn;
            }
            fprintf(stderr, "skip msg type=%u msg_id=0x%04x txn=%u len=%zd\n",
                    rh->type, rh->msg_id, rh->txn_id, rn);
        }
    }
    return -ETIMEDOUT;
}

static int download_bdf(int sock, struct sockaddr_qrtr *dst, uint16_t *txn,
                        const char *path, uint32_t board_id, uint8_t bdf_type) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "Cannot open %s: %s\n", path, strerror(errno));
        return -errno;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    if (st.st_size <= 0) {
        close(fd);
        return -EINVAL;
    }
    size_t total = (size_t)st.st_size;
    uint8_t *filebuf = malloc(total);
    if (!filebuf) { close(fd); return -ENOMEM; }
    size_t got = 0;
    while (got < total) {
        ssize_t r = read(fd, filebuf + got, total - got);
        if (r <= 0) { free(filebuf); close(fd); return -EIO; }
        got += (size_t)r;
    }
    close(fd);

    printf("Downloading %s (%zu bytes, board_id=0x%x, bdf_type=%u)...\n",
           path, total, board_id, bdf_type);

    size_t off = 0;
    uint32_t seg_id = 0;
    uint8_t tlv[7000];
    uint8_t resp[512];

    while (off < total) {
        size_t chunk = total - off;
        uint8_t end_flag = 0;
        if (chunk > QMI_WLFW_MAX_DATA_SIZE_V01) {
            chunk = QMI_WLFW_MAX_DATA_SIZE_V01;
        } else {
            end_flag = 1;
        }
        uint8_t valid = 1;
        uint32_t tot = (uint32_t)total;
        uint8_t *p = tlv;
        p = put_tlv(p, 0x01, 1, &valid);
        p = put_tlv(p, 0x10, 4, &board_id);
        p = put_tlv(p, 0x11, 4, &tot);
        p = put_tlv(p, 0x12, 4, &seg_id);
        /* TLV 0x13: u16 data_len + data bytes */
        *p++ = 0x13;
        uint16_t tlv13_len = (uint16_t)(2 + chunk);
        *p++ = tlv13_len & 0xff;
        *p++ = (tlv13_len >> 8) & 0xff;
        *p++ = chunk & 0xff;
        *p++ = (chunk >> 8) & 0xff;
        memcpy(p, filebuf + off, chunk);
        p += chunk;

        p = put_tlv(p, 0x14, 1, &end_flag);
        p = put_tlv(p, 0x15, 1, &bdf_type);

        int rn = qmi_send_recv(sock, dst, (*txn)++, QMI_WLFW_BDF_DOWNLOAD_REQ,
                               tlv, (uint16_t)(p - tlv), resp, sizeof(resp));
        if (rn < 0) {
            fprintf(stderr, "BDF seg %u send/recv failed: %d\n", seg_id, rn);
            free(filebuf);
            return rn;
        }
        uint16_t res = 0xffff, err = 0xffff;
        parse_qmi_result(resp, rn, &res, &err);
        printf("  seg %u (%zu bytes, end=%u): result=%u err=%u\n",
               seg_id, chunk, end_flag, res, err);
        if (res != 0) {
            free(filebuf);
            return -EIO;
        }
        off += chunk;
        seg_id++;
    }
    free(filebuf);
    return 0;
}

int main(int argc, char **argv) {
    int sock = qrtr_open(0);
    if (sock < 0) {
        perror("qrtr_open");
        return 1;
    }
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    /* Lookup WLFW service (0x45, v1) via qrtr_new_lookup, retry up to 15s */
    if (qrtr_new_lookup(sock, WLFW_SERVICE_ID_V01, WLFW_SERVICE_VERS_V01, 0) < 0) {
        perror("qrtr_new_lookup");
        return 1;
    }

    struct sockaddr_qrtr dst = {0};
    int found = 0;
    for (int i = 0; i < 64; i++) {
        uint8_t buf[512];
        struct sockaddr_qrtr sq;
        socklen_t sl = sizeof(sq);
        ssize_t n = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&sq, &sl);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (i >= 10) break;
                continue;
            }
            break;
        }
        struct qrtr_packet pkt;
        if (qrtr_decode(&pkt, buf, n, &sq) == 0 && pkt.type == QRTR_TYPE_NEW_SERVER) {
            if (pkt.service == WLFW_SERVICE_ID_V01) {
                dst.sq_family = AF_QIPCRTR;
                dst.sq_node = pkt.node;
                dst.sq_port = pkt.port;
                found = 1;
                printf("Found WLFW service 0x%x at %u:%u\n", pkt.service, pkt.node, pkt.port);
                break;
            }
        }
    }
    tv.tv_sec = 5;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if (!found) {
        fprintf(stderr, "WLFW service 69 not found!\n");
        return 2;
    }

    uint16_t txn = 1;
    uint8_t resp[1024];
    /* 1. Query CAP to discover board_id */
    int rn = qmi_send_recv(sock, &dst, txn++, QMI_WLFW_CAP_REQ_V01,
                           NULL, 0, resp, sizeof(resp));
    uint32_t board_id = 0xff;
    if (rn > 0) {
        uint16_t res = 0xffff, err = 0xffff;
        parse_qmi_result(resp, rn, &res, &err);
        printf("WLFW_CAP_RESP: len=%d result=%u err=%u\n", rn, res, err);
        /* Dump TLVs */
        const struct qmi_hdr *h = (const struct qmi_hdr *)resp;
        size_t off = sizeof(*h);
        size_t end = sizeof(*h) + h->msg_len;
        if (end > (size_t)rn) end = (size_t)rn;
        while (off + 3 <= end) {
            uint8_t t = resp[off];
            uint16_t l = resp[off + 1] | (resp[off + 2] << 8);
            off += 3;
            if (off + l > end) break;
            printf("  TLV 0x%02x len=%u:", t, l);
            for (uint16_t k = 0; k < l && k < 16; k++) printf(" %02x", resp[off + k]);
            printf("\n");
            if (t == 0x11 && l >= 4) {
                memcpy(&board_id, resp + off, 4);
                printf("  -> board_id = 0x%x (%u)\n", board_id, board_id);
            }
            off += l;
        }
    }

    /* Choose BDF path: arg1, or bdwlan.bXX matching board_id, else bdwlan.bin */
    char bdf_path[256] = {0};
    if (argc >= 2) {
        snprintf(bdf_path, sizeof(bdf_path), "%s", argv[1]);
    } else {
        char cand[256];
        snprintf(cand, sizeof(cand), "/vendor/firmware_mnt/image/bdwlan.b%02x", board_id & 0xff);
        if (access(cand, R_OK) == 0) {
            snprintf(bdf_path, sizeof(bdf_path), "%s", cand);
        } else {
            snprintf(bdf_path, sizeof(bdf_path), "/lib/firmware/wlan/qca_cld/bdwlan.bin");
        }
    }

    /* Optional regdb.bin first if present and --no-regdb not given */
    if (access("/lib/firmware/wlan/qca_cld/regdb.bin", R_OK) == 0 &&
        !(argc >= 3 && strcmp(argv[2], "--no-regdb") == 0)) {
        int rr = download_bdf(sock, &dst, &txn, "/lib/firmware/wlan/qca_cld/regdb.bin", board_id, 4);
        printf("regdb download rc=%d\n", rr);
    }

    /* Download BDF (bdf_type=0 BIN) */
    int br = download_bdf(sock, &dst, &txn, bdf_path, board_id, 0);
    printf("BDF download rc=%d\n", br);
    if (br < 0) {
        fprintf(stderr, "BDF download failed for %s (%d)\n", bdf_path, br);
        close(sock);
        return 3;
    }

    /* Send CAL_REPORT_REQ with meta_data_len=0 (no cached host cal) */
    uint8_t cal_tlv[16];
    uint8_t zero = 0;
    uint8_t *cp = put_tlv(cal_tlv, 0x01, 1, &zero);
    rn = qmi_send_recv(sock, &dst, txn++, QMI_WLFW_CAL_REPORT_REQ,
                       cal_tlv, (uint16_t)(cp - cal_tlv), resp, sizeof(resp));
    int exit_rc = 0;
    if (rn > 0) {
        uint16_t res = 0xffff, err = 0xffff;
        parse_qmi_result(resp, rn, &res, &err);
        printf("WLFW_CAL_REPORT_RESP: len=%d result=%u err=%u\n", rn, res, err);
        if (res != 0) exit_rc = 4;
    } else {
        fprintf(stderr, "WLFW_CAL_REPORT_REQ failed: %d\n", rn);
        exit_rc = 4;
    }

    close(sock);
    return exit_rc;
}
