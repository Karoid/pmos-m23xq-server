/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * status_bar.c - Shell-free status bar (getifaddrs + sysfs) with 100%
 *                non-blocking async TCP reachability probe integrated into poll().
 */
#define _GNU_SOURCE
#include "m23xq_term.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define PROBE_INTERVAL_MS 15000LL
#define PROBE_TIMEOUT_MS  500LL

static void probe_close(status_state_t *st) {
    if (st->probe_fd >= 0) {
        close(st->probe_fd);
        st->probe_fd = -1;
    }
    st->probe_step = 0;
    st->probe_start_ms = 0;
}

static void probe_launch_target(status_state_t *st, int step, const char *ip_str,
                                uint16_t port, int64_t now_ms) {
    probe_close(st);
    int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s < 0) return;

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, ip_str, &sa.sin_addr) != 1) {
        close(s);
        return;
    }

    int rc = connect(s, (struct sockaddr *)&sa, sizeof(sa));
    if (rc == 0) {
        close(s);
        if (!st->inet_ok) {
            st->inet_ok = 1;
            st->dirty = 1;
        }
        return;
    }
    if (errno == EINPROGRESS) {
        st->probe_fd = s;
        st->probe_step = step;
        st->probe_start_ms = now_ms;
        return;
    }
    close(s);
    if (step == 1) {
        probe_launch_target(st, 2, "8.8.8.8", 53, now_ms);
    } else if (st->inet_ok) {
        st->inet_ok = 0;
        st->dirty = 1;
    }
}

void status_init(status_state_t *st, int inet_probe_enabled) {
    memset(st, 0, sizeof(*st));
    snprintf(st->ip_text, sizeof(st->ip_text), "no-wifi");
    snprintf(st->time_text, sizeof(st->time_text), "--:--");
    snprintf(st->bat_text, sizeof(st->bat_text), "--%%");
    st->inet_probe_enabled = inet_probe_enabled ? 1 : 0;
    st->bat_pct = -1;
    st->probe_fd = -1;
    st->dirty = 1;
}

void status_cleanup(status_state_t *st) {
    probe_close(st);
}

static int read_sysfs_buf(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return 0;
}

static void read_wlan0_ipv4(char *out, size_t out_sz) {
    snprintf(out, out_sz, "no-wifi");
    struct ifaddrs *ifa_list = NULL;
    if (getifaddrs(&ifa_list) != 0) return;

    for (struct ifaddrs *ifa = ifa_list; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || !ifa->ifa_name) continue;
        if (ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP)) continue;
        if (strcmp(ifa->ifa_name, "wlan0") != 0) continue;
        const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
        char addr_buf[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &sin->sin_addr, addr_buf, sizeof(addr_buf)) != NULL) {
            snprintf(out, out_sz, "%s", addr_buf);
            break;
        }
    }
    freeifaddrs(ifa_list);
}

void status_refresh_local(status_state_t *st) {
    char ip[32];
    read_wlan0_ipv4(ip, sizeof(ip));
    if (strcmp(ip, st->ip_text) != 0) {
        snprintf(st->ip_text, sizeof(st->ip_text), "%s", ip);
        st->dirty = 1;
    }

    tzset();
    time_t wall = time(NULL);
    struct tm tm_now;
    char tbuf[16] = "--:--";
    if (localtime_r(&wall, &tm_now)) {
        snprintf(tbuf, sizeof(tbuf), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    }
    if (strcmp(tbuf, st->time_text) != 0) {
        snprintf(st->time_text, sizeof(st->time_text), "%s", tbuf);
        st->dirty = 1;
    }

    int bat = -1;
    char sbuf[32];
    if (read_sysfs_buf("/sys/class/power_supply/battery/capacity", sbuf, sizeof(sbuf)) == 0) {
        char *endp = NULL;
        long v = strtol(sbuf, &endp, 10);
        if (endp != sbuf && v >= 0 && v <= 100) bat = (int)v;
    }
    int chg = 0;
    if (read_sysfs_buf("/sys/class/power_supply/battery/status", sbuf, sizeof(sbuf)) == 0) {
        if (strstr(sbuf, "Charging") || strstr(sbuf, "Full")) chg = 1;
    }

    char bbuf[24];
    if (bat >= 0) snprintf(bbuf, sizeof(bbuf), "%d%%%s", bat, chg ? "+" : "");
    else snprintf(bbuf, sizeof(bbuf), "--%%");

    if (bat != st->bat_pct || chg != st->bat_chg || strcmp(bbuf, st->bat_text) != 0) {
        st->bat_pct = bat;
        st->bat_chg = chg;
        snprintf(st->bat_text, sizeof(st->bat_text), "%s", bbuf);
        st->dirty = 1;
    }
}

void status_probe_on_writable(status_state_t *st, int64_t now_ms) {
    if (st->probe_fd < 0) return;
    int err = 0;
    socklen_t elen = sizeof(err);
    int ok = (getsockopt(st->probe_fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0);
    int cur_step = st->probe_step;
    probe_close(st);

    if (ok) {
        if (!st->inet_ok) {
            st->inet_ok = 1;
            st->dirty = 1;
        }
        return;
    }
    if (cur_step == 1) {
        probe_launch_target(st, 2, "8.8.8.8", 53, now_ms);
    } else if (st->inet_ok) {
        st->inet_ok = 0;
        st->dirty = 1;
    }
}

void status_tick(status_state_t *st, int64_t now_ms) {
    if (st->last_status_ms == 0 || now_ms - st->last_status_ms >= 5000LL) {
        st->last_status_ms = now_ms;
        status_refresh_local(st);
    }

    if (!st->inet_probe_enabled) return;

    if (st->probe_fd >= 0 && now_ms - st->probe_start_ms >= PROBE_TIMEOUT_MS) {
        int cur_step = st->probe_step;
        probe_close(st);
        if (cur_step == 1) {
            probe_launch_target(st, 2, "8.8.8.8", 53, now_ms);
        } else if (st->inet_ok) {
            st->inet_ok = 0;
            st->dirty = 1;
        }
    }

    if (st->probe_fd < 0 &&
        (st->last_inet_check_ms == 0 || now_ms - st->last_inet_check_ms >= PROBE_INTERVAL_MS)) {
        st->last_inet_check_ms = now_ms;
        probe_launch_target(st, 1, "1.1.1.1", 443, now_ms);
    }
}

void status_render(fb_state_t *fb, const layout_t *l, const status_state_t *st) {
    int sc = l->bar_scale;
    int cw = 8 * sc;
    int ty = l->bar_text_y;

    fill_rect(fb, 0, 0, l->fb_w, l->bar_h, COL_BAR_BG);
    fill_rect(fb, 0, l->bar_h, l->fb_w, 2, COL_BAR_DIV);

    /* Left of teardrop notch */
    int has_wifi_ip = (strcmp(st->ip_text, "no-wifi") != 0);
    uint32_t net_col = st->inet_probe_enabled
        ? (st->inet_ok ? COL_ACCENT_GREEN : COL_ACCENT_RED)
        : (has_wifi_ip ? COL_ACCENT_BLUE : COL_ACCENT_RED);
    const char *net_lbl = st->inet_probe_enabled
        ? (st->inet_ok ? "NET" : "OFF")
        : (has_wifi_ip ? "LAN" : "OFF");

    int dot_sz = 8 * sc;
    int lx = l->bar_left_x;
    fill_rect(fb, lx, ty + 4 * sc, dot_sz, dot_sz, net_col);
    lx += dot_sz + 5 * sc;
    draw_str_utf8(fb, lx, ty, net_lbl, sc, net_col, COL_BAR_BG, 0);
    lx += 4 * cw;
    draw_str_utf8(fb, lx, ty, st->ip_text, sc, COL_MUTED_TEXT, COL_BAR_BG, 0);

    /* Right of teardrop notch: [HH:MM] [battery] [pct] [OFF] */
    int off_x = l->off_x;
    fill_rect(fb, off_x, l->off_y, l->off_w, l->off_h, 0xFF3B242BU);
    draw_rect_border(fb, off_x, l->off_y, l->off_w, l->off_h, 2, COL_ACCENT_RED);
    int off_tw = 3 * cw;
    int off_th = 16 * sc;
    draw_str_utf8(fb, off_x + (l->off_w - off_tw) / 2,
                  l->off_y + (l->off_h - off_th) / 2,
                  "OFF", sc, COL_ACCENT_RED, 0, 0);

    uint32_t bat_col = (st->bat_pct >= 0 && st->bat_pct < 20) ? COL_ACCENT_RED :
                       (st->bat_pct >= 0 && st->bat_pct < 50) ? COL_ACCENT_YELLOW : COL_ACCENT_GREEN;

    int bat_text_w = 5 * cw; /* up to "100%+" */
    int bat_text_x = off_x - 20 * sc - bat_text_w;
    if (l->fb_w == 1080) bat_text_x = 770;
    draw_str_utf8(fb, bat_text_x, ty, st->bat_text, sc, bat_col, COL_BAR_BG, 0);

    int bat_icon_w = 15 * sc;
    int bat_icon_h = 11 * sc;
    int bat_icon_x = bat_text_x - bat_icon_w - 6 * sc;
    int bat_icon_y = ty + 2 * sc;
    draw_rect_border(fb, bat_icon_x, bat_icon_y, bat_icon_w, bat_icon_h, 2, bat_col);
    fill_rect(fb, bat_icon_x + bat_icon_w, bat_icon_y + 3 * sc, 2 * sc, 5 * sc, bat_col);
    if (st->bat_pct > 0) {
        int max_fw = bat_icon_w - 8;
        int fw = (st->bat_pct * max_fw) / 100;
        if (fw > max_fw) fw = max_fw;
        if (fw < 2) fw = 2;
        fill_rect(fb, bat_icon_x + 4, bat_icon_y + 4, fw, bat_icon_h - 8,
                  st->bat_chg ? COL_ACCENT_BLUE : bat_col);
    }

    int time_x = bat_icon_x - 5 * cw - 8 * sc;
    if (l->fb_w == 1080) time_x = 632;
    draw_str_utf8(fb, time_x, ty, st->time_text, sc, COL_DEF_FG, COL_BAR_BG, 0);
}
