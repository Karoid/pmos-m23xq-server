/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * m23xq_term.c - Lightweight native DRM/KMS Terminal + Touch Keyboard for Galaxy Buddy2 (m23xq)
 * Zero Mesa/Wayland/X11 dependencies (~66 KB binary, ~344 KB VmRSS + ~10.4 MiB DRM dumb buffer).
 * Security note: Spawns /bin/login so local physical console access requires account authentication.
 * Supports:
 *  - Direct DRM/KMS 1080x2408 XRGB8888 output on DSI-1 + backlight control
 *  - Full PTY interactive Linux shell with VT100/ANSI escape & color support
 *  - Responsive multi-layer touch keyboard (QWERTY, SHIFT, SYM/123, CTRL, ESC, TAB, Arrows)
 *  - Hardware Power button sleep/wake (powers off LCD + touchscreen cleanly while keeping shell alive)
 *  - Volume Up/Down backlight brightness control
 *  - Physical USB OTG / Bluetooth keyboard input simultaneously
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <linux/input.h>
#include <drm.h>
#include <drm_mode.h>

#include "font8x16.h"

/* ===== Display / DRM state ===== */
static int g_drm_fd = -1;
static uint32_t g_conn_id = 0;
static uint32_t g_crtc_id = 0;
static uint32_t g_fb_id = 0;
static uint32_t g_handle = 0;
static uint32_t g_width = 1080;
static uint32_t g_height = 2408;
static uint32_t g_pitch = 0;
static uint64_t g_fb_size = 0;
static uint32_t *g_fb = NULL;
static struct drm_mode_modeinfo g_mode;
static int g_screen_on = 0;
static int g_brightness = 180;
static volatile sig_atomic_t g_quit = 0;

static void on_sig(int s) { (void)s; g_quit = 1; }

static void set_backlight(int val) {
    if (val < 0) val = 0;
    if (val > 306) val = 306;
    int fd = open("/sys/class/backlight/panel0-backlight/brightness", O_WRONLY);
    if (fd >= 0) {
        char buf[16];
        int n = snprintf(buf, sizeof(buf), "%d\n", val);
        if (write(fd, buf, (size_t)n) < 0) {}
        close(fd);
    }
}

static int drm_set_power(int on) {
    if (g_drm_fd < 0) return -1;
    struct drm_mode_crtc crtc;
    memset(&crtc, 0, sizeof(crtc));
    crtc.crtc_id = g_crtc_id;
    if (on) {
        crtc.fb_id = g_fb_id;
        crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&g_conn_id;
        crtc.count_connectors = 1;
        crtc.mode = g_mode;
        crtc.mode_valid = 1;
        if (ioctl(g_drm_fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) return -1;
        g_screen_on = 1;
        set_backlight(g_brightness);
        /* Samsung SDE splash disable resets backlight ~170ms after first cold-boot SETCRTC */
        usleep(350000);
        set_backlight(g_brightness);
    } else {
        set_backlight(0);
        crtc.fb_id = 0;
        crtc.count_connectors = 0;
        crtc.mode_valid = 0;
        ioctl(g_drm_fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
        g_screen_on = 0;
    }
    return 0;
}

static time_t mono_sec(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) return ts.tv_sec;
    return time(NULL);
}

static int drm_init(void) {
    g_drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (g_drm_fd < 0) {
        perror("open /dev/dri/card0");
        return -1;
    }
    ioctl(g_drm_fd, DRM_IOCTL_SET_MASTER, 0);

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof(res));
    if (ioctl(g_drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        perror("DRM_IOCTL_MODE_GETRESOURCES");
        return -1;
    }
    uint32_t conns[32] = {0}, crtcs[32] = {0}, encs[32] = {0}, fbs[32] = {0};
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.crtc_id_ptr      = (uint64_t)(uintptr_t)crtcs;
    res.encoder_id_ptr   = (uint64_t)(uintptr_t)encs;
    res.fb_id_ptr        = (uint64_t)(uintptr_t)fbs;
    if (res.count_connectors > 32) res.count_connectors = 32;
    if (res.count_crtcs > 32) res.count_crtcs = 32;
    if (res.count_encoders > 32) res.count_encoders = 32;
    if (res.count_fbs > 32) res.count_fbs = 32;
    if (ioctl(g_drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) return -1;
    /* Kernel overwrites count_* with total device counts; re-clamp to local buffer capacities */
    uint32_t n_conns = res.count_connectors > 32 ? 32 : res.count_connectors;
    uint32_t n_crtcs = res.count_crtcs > 32 ? 32 : res.count_crtcs;

    for (uint32_t i = 0; i < n_conns; i++) {
        struct drm_mode_get_connector conn;
        memset(&conn, 0, sizeof(conn));
        conn.connector_id = conns[i];
        if (ioctl(g_drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;
        if (conn.connection != 1 || conn.count_modes == 0) continue; /* 1 = CONNECTED */

        struct drm_mode_modeinfo modes[16];
        uint32_t c_encs[16] = {0}, props[32] = {0};
        uint64_t prop_vals[32] = {0};
        memset(modes, 0, sizeof(modes));
        conn.modes_ptr    = (uint64_t)(uintptr_t)modes;
        conn.encoders_ptr = (uint64_t)(uintptr_t)c_encs;
        conn.props_ptr    = (uint64_t)(uintptr_t)props;
        conn.prop_values_ptr = (uint64_t)(uintptr_t)prop_vals;
        if (conn.count_modes > 16) conn.count_modes = 16;
        if (conn.count_encoders > 16) conn.count_encoders = 16;
        if (conn.count_props > 32) conn.count_props = 32;
        if (ioctl(g_drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;
        uint32_t n_modes = conn.count_modes > 16 ? 16 : conn.count_modes;
        uint32_t n_c_encs = conn.count_encoders > 16 ? 16 : conn.count_encoders;
        if (n_modes == 0) continue;

        g_conn_id = conn.connector_id;
        /* Prefer 60Hz mode if present (lower power), else modes[0] */
        g_mode = modes[0];
        for (uint32_t m = 0; m < n_modes; m++) {
            if (strstr(modes[m].name, "x60x") != NULL) {
                g_mode = modes[m];
                break;
            }
        }
        g_width = g_mode.hdisplay;
        g_height = g_mode.vdisplay;

        /* Find matching CRTC */
        uint32_t enc_id = conn.encoder_id ? conn.encoder_id : (n_c_encs ? c_encs[0] : 0);
        if (enc_id) {
            struct drm_mode_get_encoder enc;
            memset(&enc, 0, sizeof(enc));
            enc.encoder_id = enc_id;
            if (ioctl(g_drm_fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0) {
                if (enc.crtc_id) {
                    g_crtc_id = enc.crtc_id;
                } else {
                    for (uint32_t c = 0; c < n_crtcs && c < 32; c++) {
                        if (enc.possible_crtcs & (1U << c)) {
                            g_crtc_id = crtcs[c];
                            break;
                        }
                    }
                }
            }
        }
        if (!g_crtc_id && n_crtcs > 0) g_crtc_id = crtcs[0];
        break;
    }

    if (!g_conn_id || !g_crtc_id) {
        fprintf(stderr, "No connected DRM display found\n");
        return -1;
    }

    struct drm_mode_create_dumb creq;
    memset(&creq, 0, sizeof(creq));
    creq.width = g_width;
    creq.height = g_height;
    creq.bpp = 32;
    if (ioctl(g_drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        perror("DRM_IOCTL_MODE_CREATE_DUMB");
        return -1;
    }
    g_handle = creq.handle;
    g_pitch = creq.pitch;
    g_fb_size = creq.size;

    struct drm_mode_fb_cmd fb;
    memset(&fb, 0, sizeof(fb));
    fb.width = g_width;
    fb.height = g_height;
    fb.pitch = g_pitch;
    fb.bpp = 32;
    fb.depth = 24;
    fb.handle = g_handle;
    if (ioctl(g_drm_fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0) {
        perror("DRM_IOCTL_MODE_ADDFB");
        return -1;
    }
    g_fb_id = fb.fb_id;

    struct drm_mode_map_dumb mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.handle = g_handle;
    if (ioctl(g_drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        perror("DRM_IOCTL_MODE_MAP_DUMB");
        return -1;
    }
    g_fb = mmap(NULL, g_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_drm_fd, mreq.offset);
    if (g_fb == MAP_FAILED) {
        perror("mmap dumb fb");
        g_fb = NULL;
        return -1;
    }
    memset(g_fb, 0, g_fb_size);
    return drm_set_power(1);
}

static void drm_flush(void) {
    if (!g_screen_on || g_drm_fd < 0) return;
    struct drm_mode_fb_dirty_cmd dirty;
    memset(&dirty, 0, sizeof(dirty));
    dirty.fb_id = g_fb_id;
    ioctl(g_drm_fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

/* ===== 2D Drawing Primitives ===== */
static inline void fill_rect(int x, int y, int w, int h, uint32_t col) {
    if (!g_fb) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)g_width) w = (int)g_width - x;
    if (y + h > (int)g_height) h = (int)g_height - y;
    if (w <= 0 || h <= 0) return;
    uint32_t stride = g_pitch / 4;
    for (int r = y; r < y + h; r++) {
        uint32_t *line = g_fb + (size_t)r * stride + x;
        for (int c = 0; c < w; c++) line[c] = col;
    }
}

static void draw_rect_border(int x, int y, int w, int h, int bw, uint32_t col) {
    fill_rect(x, y, w, bw, col);
    fill_rect(x, y + h - bw, w, bw, col);
    fill_rect(x, y, bw, h, col);
    fill_rect(x + w - bw, y, bw, h, col);
}

static void draw_char(int px, int py, char ch, int scale, uint32_t fg, uint32_t bg, int draw_bg) {
    if (!g_fb) return;
    unsigned char uc = (unsigned char)ch;
    if (uc < 32 || uc > 126) uc = '?';
    const unsigned char *glyph = font8x16[uc - 32];
    uint32_t stride = g_pitch / 4;
    for (int gy = 0; gy < 16; gy++) {
        unsigned char bits = glyph[gy];
        for (int sy = 0; sy < scale; sy++) {
            int dy = py + gy * scale + sy;
            if (dy < 0 || dy >= (int)g_height) continue;
            uint32_t *line = g_fb + (size_t)dy * stride;
            for (int gx = 0; gx < 8; gx++) {
                int on = (bits & (0x80 >> gx)) != 0;
                if (!on && !draw_bg) continue;
                uint32_t col = on ? fg : bg;
                int bx = px + gx * scale;
                for (int sx = 0; sx < scale; sx++) {
                    int dx = bx + sx;
                    if (dx >= 0 && dx < (int)g_width) line[dx] = col;
                }
            }
        }
    }
}

static void draw_str(int px, int py, const char *s, int scale, uint32_t fg, uint32_t bg, int draw_bg) {
    int x = px;
    while (*s) {
        draw_char(x, py, *s, scale, fg, bg, draw_bg);
        x += 8 * scale;
        s++;
    }
}

/* ===== Terminal Emulator (65 cols x 44 rows, 2x 8x16 = 16x32 px) ===== */
#define TERM_X0    20
#define TERM_Y0    96
#define TERM_SCALE 2
#define CELL_W     (8 * TERM_SCALE)
#define CELL_H     (16 * TERM_SCALE)
#define TERM_COLS  65
#define TERM_ROWS  44

static const uint32_t ANSI_COLORS[16] = {
    0xFF10141A, 0xFFE06C75, 0xFF98C379, 0xFFE5C07B,
    0xFF61AFEF, 0xFFC678DD, 0xFF56B6C2, 0xFFDCDFE4,
    0xFF5C6370, 0xFFFF7A85, 0xFFB5E890, 0xFFFFD68A,
    0xFF7CC4FF, 0xFFE096F5, 0xFF70D8E6, 0xFFFFFFFF
};

typedef struct {
    char ch;
    uint8_t fg;
    uint8_t bg;
} cell_t;

static cell_t g_cells[TERM_ROWS][TERM_COLS];
static int g_cx = 0, g_cy = 0;
static uint8_t g_cur_fg = 7, g_cur_bg = 0;
static int g_cur_bold = 0, g_cur_rev = 0;
static int g_esc_state = 0; /* 0=normal, 1=ESC, 2=CSI, 3=OSC */
static char g_csi_buf[64];
static int g_csi_len = 0;
static int g_term_dirty = 1;

static void term_clamp_cursor(void) {
    if (g_cy < 0) g_cy = 0;
    if (g_cy >= TERM_ROWS) g_cy = TERM_ROWS - 1;
    if (g_cx < 0) g_cx = 0;
    if (g_cx >= TERM_COLS) g_cx = TERM_COLS - 1;
}

static void term_clear_row(int r) {
    if (r < 0 || r >= TERM_ROWS) return;
    for (int c = 0; c < TERM_COLS; c++) {
        g_cells[r][c].ch = ' ';
        g_cells[r][c].fg = 7;
        g_cells[r][c].bg = 0;
    }
}

static void term_clear_all(void) {
    for (int r = 0; r < TERM_ROWS; r++) term_clear_row(r);
    g_cx = 0; g_cy = 0;
    g_term_dirty = 1;
}

static void term_scroll(void) {
    memmove(&g_cells[0][0], &g_cells[1][0], sizeof(g_cells[0]) * (TERM_ROWS - 1));
    term_clear_row(TERM_ROWS - 1);
    g_term_dirty = 1;
}

static void term_newline(void) {
    g_cy++;
    if (g_cy >= TERM_ROWS) {
        g_cy = TERM_ROWS - 1;
        term_scroll();
    }
}

static void term_handle_csi(char cmd) {
    int params[8] = {0};
    int nparams = 0;
    char *p = g_csi_buf;
    if (*p == '?' || *p == '>') p++;
    while (*p && nparams < 8) {
        if (*p >= '0' && *p <= '9') {
            int val = 0;
            while (*p >= '0' && *p <= '9') {
                val = val * 10 + (*p - '0');
                if (val > 9999) val = 9999;
                p++;
            }
            params[nparams++] = val;
        }
        if (*p == ';') {
            if (nparams == 0 && nparams < 8) nparams = 1;
            p++;
        } else {
            break;
        }
    }
    int p0 = (nparams > 0) ? params[0] : 0;
    int p1 = (nparams > 1) ? params[1] : 0;
    term_clamp_cursor();

    switch (cmd) {
        case 'H': case 'f':
            g_cy = (p0 > 0 ? p0 - 1 : 0);
            g_cx = (p1 > 0 ? p1 - 1 : 0);
            term_clamp_cursor();
            break;
        case 'A': g_cy -= (p0 > 0 ? p0 : 1); term_clamp_cursor(); break;
        case 'B': g_cy += (p0 > 0 ? p0 : 1); term_clamp_cursor(); break;
        case 'C': g_cx += (p0 > 0 ? p0 : 1); term_clamp_cursor(); break;
        case 'D': g_cx -= (p0 > 0 ? p0 : 1); term_clamp_cursor(); break;
        case 'G': g_cx = (p0 > 0 ? p0 - 1 : 0); term_clamp_cursor(); break;
        case 'J':
            if (p0 == 2 || p0 == 3) {
                term_clear_all();
            } else if (p0 == 0) {
                for (int c = g_cx; c < TERM_COLS; c++) { g_cells[g_cy][c].ch = ' '; g_cells[g_cy][c].fg = 7; g_cells[g_cy][c].bg = 0; }
                for (int r = g_cy + 1; r < TERM_ROWS; r++) term_clear_row(r);
            }
            break;
        case 'K':
            if (p0 == 0) {
                for (int c = g_cx; c < TERM_COLS; c++) { g_cells[g_cy][c].ch = ' '; g_cells[g_cy][c].fg = 7; g_cells[g_cy][c].bg = 0; }
            } else if (p0 == 2) {
                term_clear_row(g_cy);
            }
            break;
        case 'm':
            if (nparams == 0) { g_cur_fg = 7; g_cur_bg = 0; g_cur_bold = 0; g_cur_rev = 0; }
            for (int i = 0; i < nparams; i++) {
                int v = params[i];
                if (v == 0) { g_cur_fg = 7; g_cur_bg = 0; g_cur_bold = 0; g_cur_rev = 0; }
                else if (v == 1) g_cur_bold = 1;
                else if (v == 7) g_cur_rev = 1;
                else if (v == 27) g_cur_rev = 0;
                else if (v >= 30 && v <= 37) g_cur_fg = (uint8_t)(v - 30);
                else if (v == 39) g_cur_fg = 7;
                else if (v >= 40 && v <= 47) g_cur_bg = (uint8_t)(v - 40);
                else if (v == 49) g_cur_bg = 0;
                else if (v >= 90 && v <= 97) g_cur_fg = (uint8_t)(v - 90 + 8);
                else if (v >= 100 && v <= 107) g_cur_bg = (uint8_t)(v - 100 + 8);
            }
            break;
        default: break;
    }
    term_clamp_cursor();
    g_term_dirty = 1;
}

static void term_feed(const char *buf, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (g_esc_state == 1) {
            if (c == '[') { g_esc_state = 2; g_csi_len = 0; g_csi_buf[0] = '\0'; }
            else if (c == ']') { g_esc_state = 3; }
            else { g_esc_state = 0; }
            continue;
        } else if (g_esc_state == 2) {
            if (c >= 0x40 && c <= 0x7E) {
                g_csi_buf[g_csi_len] = '\0';
                term_handle_csi((char)c);
                g_esc_state = 0;
            } else if (g_csi_len < (int)sizeof(g_csi_buf) - 1) {
                g_csi_buf[g_csi_len++] = (char)c;
            }
            continue;
        } else if (g_esc_state == 3) {
            if (c == '\007' || c == '\\') g_esc_state = 0;
            continue;
        }

        if (c == 0x1B) { g_esc_state = 1; continue; }
        if (c == '\r') { g_cx = 0; g_term_dirty = 1; continue; }
        if (c == '\n') { term_newline(); g_term_dirty = 1; continue; }
        if (c == '\b' || c == 0x7F) { if (g_cx > 0) g_cx--; g_term_dirty = 1; continue; }
        if (c == '\t') { g_cx = (g_cx + 8) & ~7; if (g_cx >= TERM_COLS) { g_cx = 0; term_newline(); } g_term_dirty = 1; continue; }
        if (c < 32) continue;
        if (c >= 127) c = '.';

        uint8_t fg = g_cur_fg;
        uint8_t bg = g_cur_bg;
        if (g_cur_bold && fg < 8) fg += 8;
        if (g_cur_rev) { uint8_t t = fg; fg = bg; bg = t; }

        term_clamp_cursor();
        g_cells[g_cy][g_cx].ch = (char)c;
        g_cells[g_cy][g_cx].fg = fg;
        g_cells[g_cy][g_cx].bg = bg;
        g_cx++;
        if (g_cx >= TERM_COLS) {
            g_cx = 0;
            term_newline();
        }
        g_term_dirty = 1;
    }
}

static void render_terminal(void) {
    fill_rect(0, 88, (int)g_width, 1460, 0xFF10141A);
    for (int r = 0; r < TERM_ROWS; r++) {
        int py = TERM_Y0 + r * CELL_H;
        for (int c = 0; c < TERM_COLS; c++) {
            cell_t cell = g_cells[r][c];
            int is_cur = (r == g_cy && c == g_cx);
            uint32_t fg = is_cur ? 0xFF10141A : ANSI_COLORS[cell.fg & 15];
            uint32_t bg = is_cur ? 0xFF98C379 : ANSI_COLORS[cell.bg & 15];
            draw_char(TERM_X0 + c * CELL_W, py, cell.ch, TERM_SCALE, fg, bg, 1);
        }
    }
    g_term_dirty = 0;
}

/* ===== Status Bar ===== */
static char g_status_text[128] = "Buddy2 Linux | Terminal Ready";

static void update_status_text(void) {
    char ip[32] = "no-wifi";
    FILE *fp = popen("ip -4 -o addr show wlan0 2>/dev/null | awk '{split($4,a,\"/\"); print a[1]}'", "r");
    if (fp) {
        if (fgets(ip, sizeof(ip), fp)) {
            char *nl = strchr(ip, '\n');
            if (nl) *nl = '\0';
        }
        pclose(fp);
    }
    int bat = -1;
    FILE *bf = fopen("/sys/class/power_supply/battery/capacity", "r");
    if (bf) { if (fscanf(bf, "%d", &bat) != 1) bat = -1; fclose(bf); }
    if (bat >= 0)
        snprintf(g_status_text, sizeof(g_status_text), "Buddy2 Linux | %s | BAT %d%%", ip, bat);
    else
        snprintf(g_status_text, sizeof(g_status_text), "Buddy2 Linux | %s", ip);
}

static void render_status_bar(void) {
    fill_rect(0, 0, (int)g_width, 86, 0xFF1E242E);
    fill_rect(0, 86, (int)g_width, 2, 0xFF3A4454);
    draw_str(20, 26, g_status_text, 2, 0xFF98C379, 0xFF1E242E, 0);
    /* Top-right [OFF] screen-sleep button (x=930..1068, y=10..76) */
    fill_rect(930, 12, 136, 62, 0xFF3B242B);
    draw_rect_border(930, 12, 136, 62, 2, 0xFFE06C75);
    draw_str(962, 27, "OFF", 2, 0xFFE06C75, 0, 0);
}

/* ===== Touch On-Screen Keyboard (y = 1552..2396) ===== */
enum {
    K_CHAR = 0, K_SHIFT, K_SYM, K_CTRL, K_BS, K_ENTER, K_ESC, K_TAB,
    K_UP, K_DOWN, K_LEFT, K_RIGHT
};

typedef struct {
    int x, y, w, h;
    int kind;
    const char *label;
    const char *sym_label;
    char ch;
    char shift_ch;
    char sym_ch;
} vkey_t;

static vkey_t g_keys[64];
static int g_num_keys = 0;
static int g_shift = 0;
static int g_sym = 0;
static int g_ctrl = 0;
static int g_pressed_key = -1;
static int g_kbd_dirty = 1;

static void add_key(int x, int y, int w, int h, int kind,
                    const char *label, const char *sym_label,
                    char ch, char shift_ch, char sym_ch) {
    if (g_num_keys >= 64) return;
    vkey_t *k = &g_keys[g_num_keys++];
    k->x = x; k->y = y; k->w = w; k->h = h;
    k->kind = kind;
    k->label = label;
    k->sym_label = sym_label ? sym_label : label;
    k->ch = ch; k->shift_ch = shift_ch; k->sym_ch = sym_ch;
}

static void init_keyboard(void) {
    g_num_keys = 0;
    int pad = 8;
    /* Row 0: Control bar (y=1560, h=110) */
    const char *r0_lbl[9] = {"ESC", "TAB", "CTL", "/", "-", "UP", "DN", "LT", "RT"};
    int r0_knd[9] = {K_ESC, K_TAB, K_CTRL, K_CHAR, K_CHAR, K_UP, K_DOWN, K_LEFT, K_RIGHT};
    char r0_ch[9] = {0, 0, 0, '/', '-', 0, 0, 0, 0};
    char r0_sy[9] = {0, 0, 0, '\\', '_', 0, 0, 0, 0};
    int w0 = (1080 - pad * 10) / 9;
    for (int i = 0; i < 9; i++) {
        add_key(pad + i * (w0 + pad), 1560, w0, 110, r0_knd[i], r0_lbl[i],
                i == 3 ? "\\" : (i == 4 ? "_" : r0_lbl[i]), r0_ch[i], r0_sy[i], r0_sy[i]);
    }

    /* Row 1: q..p / 1..0 (y=1684, h=156) */
    const char *r1 = "qwertyuiop";
    const char *r1s = "1234567890";
    static char r1l[10][2], r1sl[10][2];
    int w1 = (1080 - pad * 11) / 10;
    for (int i = 0; i < 10; i++) {
        r1l[i][0] = r1[i]; r1l[i][1] = 0;
        r1sl[i][0] = r1s[i]; r1sl[i][1] = 0;
        add_key(pad + i * (w1 + pad), 1684, w1, 156, K_CHAR, r1l[i], r1sl[i],
                r1[i], (char)(r1[i] - 32), r1s[i]);
    }

    /* Row 2: a..l / !@#$%^&*( (y=1854, h=156) */
    const char *r2 = "asdfghjkl";
    const char *r2s = "!@#$%^&*(";
    static char r2l[9][2], r2sl[9][2];
    int w2 = (1080 - pad * 10) / 9;
    for (int i = 0; i < 9; i++) {
        r2l[i][0] = r2[i]; r2l[i][1] = 0;
        r2sl[i][0] = r2s[i]; r2sl[i][1] = 0;
        add_key(pad + i * (w2 + pad), 1854, w2, 156, K_CHAR, r2l[i], r2sl[i],
                r2[i], (char)(r2[i] - 32), r2s[i]);
    }

    /* Row 3: SHF + z..m + BS (y=2024, h=156) */
    const char *r3 = "zxcvbnm";
    const char *r3s = ")_+=[];";
    static char r3l[7][2], r3sl[7][2];
    int sw = 136;
    int bw = 148;
    int rem = 1080 - sw - bw - pad * 10;
    int w3 = rem / 7;
    int x = pad;
    add_key(x, 2024, sw, 156, K_SHIFT, "SHF", "SHF", 0, 0, 0);
    x += sw + pad;
    for (int i = 0; i < 7; i++) {
        r3l[i][0] = r3[i]; r3l[i][1] = 0;
        r3sl[i][0] = r3s[i]; r3sl[i][1] = 0;
        add_key(x, 2024, w3, 156, K_CHAR, r3l[i], r3sl[i],
                r3[i], (char)(r3[i] - 32), r3s[i]);
        x += w3 + pad;
    }
    add_key(x, 2024, 1080 - x - pad, 156, K_BS, "BS", "BS", 0, 0, 0);

    /* Row 4: 123, ',', SPACE, '.', ':', ENTER (y=2194, h=172) */
    add_key(pad, 2194, 150, 172, K_SYM, "123", "ABC", 0, 0, 0);
    add_key(166, 2194, 100, 172, K_CHAR, ",", "'", ',', '<', '\'');
    add_key(274, 2194, 380, 172, K_CHAR, "SPACE", "SPACE", ' ', ' ', ' ');
    add_key(662, 2194, 100, 172, K_CHAR, ".", "\"", '.', '>', '"');
    add_key(770, 2194, 100, 172, K_CHAR, ":", "|", ':', '~', '|');
    add_key(878, 2194, 194, 172, K_ENTER, "ENTER", "ENTER", 0, 0, 0);
}

static void render_keyboard(void) {
    fill_rect(0, 1548, (int)g_width, (int)g_height - 1548, 0xFF141820);
    fill_rect(0, 1548, (int)g_width, 3, 0xFF3A4454);
    for (int i = 0; i < g_num_keys; i++) {
        vkey_t *k = &g_keys[i];
        int active = (i == g_pressed_key) ||
                     (k->kind == K_SHIFT && g_shift) ||
                     (k->kind == K_SYM && g_sym) ||
                     (k->kind == K_CTRL && g_ctrl);
        uint32_t bg = 0xFF252C38;
        uint32_t bd = 0xFF3F4A5E;
        uint32_t fg = 0xFFECEFF4;
        if (k->kind == K_ENTER) { bg = 0xFF1F4A38; bd = 0xFF98C379; fg = 0xFF98C379; }
        else if (k->kind == K_BS) { bg = 0xFF3D252C; bd = 0xFFE06C75; fg = 0xFFE06C75; }
        else if (k->kind != K_CHAR) { bg = 0xFF1D2430; }
        if (active) { bg = 0xFF4C78A8; bd = 0xFFFFFFFF; fg = 0xFFFFFFFF; }

        fill_rect(k->x, k->y, k->w, k->h, bg);
        draw_rect_border(k->x, k->y, k->w, k->h, 2, bd);

        char tmp[16];
        const char *lbl = g_sym ? k->sym_label : k->label;
        if (!g_sym && g_shift && k->kind == K_CHAR && k->shift_ch && strlen(lbl) == 1) {
            tmp[0] = k->shift_ch; tmp[1] = '\0';
            lbl = tmp;
        }
        int sc = (strlen(lbl) == 1) ? 3 : 2;
        int tw = (int)strlen(lbl) * 8 * sc;
        int th = 16 * sc;
        draw_str(k->x + (k->w - tw) / 2, k->y + (k->h - th) / 2, lbl, sc, fg, bg, 0);
    }
    g_kbd_dirty = 0;
}

static void send_pty(int pty_fd, const char *s, size_t n) {
    if (pty_fd >= 0 && n > 0) {
        if (write(pty_fd, s, n) < 0) {}
    }
}

static void handle_touch_tap(int tx, int ty, int pty_fd) {
    /* Status bar [OFF] button */
    if (ty < 88 && tx >= 920) {
        drm_set_power(0);
        return;
    }
    for (int i = 0; i < g_num_keys; i++) {
        vkey_t *k = &g_keys[i];
        if (tx >= k->x && tx < k->x + k->w && ty >= k->y && ty < k->y + k->h) {
            g_pressed_key = i;
            g_kbd_dirty = 1;
            switch (k->kind) {
                case K_SHIFT: g_shift = !g_shift; break;
                case K_SYM:   g_sym = !g_sym; g_shift = 0; break;
                case K_CTRL:  g_ctrl = !g_ctrl; break;
                case K_BS:    send_pty(pty_fd, "\x7f", 1); break;
                case K_ENTER: send_pty(pty_fd, "\r", 1); break;
                case K_ESC:   send_pty(pty_fd, "\x1b", 1); break;
                case K_TAB:   send_pty(pty_fd, "\t", 1); break;
                case K_UP:    send_pty(pty_fd, "\x1b[A", 3); break;
                case K_DOWN:  send_pty(pty_fd, "\x1b[B", 3); break;
                case K_RIGHT: send_pty(pty_fd, "\x1b[C", 3); break;
                case K_LEFT:  send_pty(pty_fd, "\x1b[D", 3); break;
                case K_CHAR: {
                    char c = g_sym ? k->sym_ch : (g_shift ? k->shift_ch : k->ch);
                    if (g_ctrl) {
                        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
                        else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);
                        g_ctrl = 0;
                    }
                    send_pty(pty_fd, &c, 1);
                    if (g_shift) g_shift = 0;
                    break;
                }
            }
            return;
        }
    }
}

/* Physical USB/BT keyboard keycode translation */
static int g_hw_shift = 0, g_hw_ctrl = 0;
static void handle_hw_key(uint16_t code, int32_t value, int pty_fd) {
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) { g_hw_shift = (value != 0); return; }
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) { g_hw_ctrl = (value != 0); return; }
    if (value == 0) return; /* key release */

    if (code == KEY_POWER) {
        drm_set_power(!g_screen_on);
        if (g_screen_on) { g_term_dirty = 1; g_kbd_dirty = 1; }
        return;
    }
    if (code == KEY_VOLUMEUP && g_screen_on) { g_brightness += 40; if (g_brightness > 306) g_brightness = 306; set_backlight(g_brightness); return; }
    if (code == KEY_VOLUMEDOWN && g_screen_on) { g_brightness -= 40; if (g_brightness < 20) g_brightness = 20; set_backlight(g_brightness); return; }

    if (!g_screen_on) return;

    switch (code) {
        case KEY_ENTER: case KEY_KPENTER: send_pty(pty_fd, "\r", 1); return;
        case KEY_BACKSPACE: send_pty(pty_fd, "\x7f", 1); return;
        case KEY_TAB: send_pty(pty_fd, "\t", 1); return;
        case KEY_ESC: send_pty(pty_fd, "\x1b", 1); return;
        case KEY_UP: send_pty(pty_fd, "\x1b[A", 3); return;
        case KEY_DOWN: send_pty(pty_fd, "\x1b[B", 3); return;
        case KEY_RIGHT: send_pty(pty_fd, "\x1b[C", 3); return;
        case KEY_LEFT: send_pty(pty_fd, "\x1b[D", 3); return;
        default: break;
    }
    static const char map_lo[128] = {
        [KEY_1]='1',[KEY_2]='2',[KEY_3]='3',[KEY_4]='4',[KEY_5]='5',
        [KEY_6]='6',[KEY_7]='7',[KEY_8]='8',[KEY_9]='9',[KEY_0]='0',
        [KEY_MINUS]='-',[KEY_EQUAL]='=',[KEY_Q]='q',[KEY_W]='w',[KEY_E]='e',
        [KEY_R]='r',[KEY_T]='t',[KEY_Y]='y',[KEY_U]='u',[KEY_I]='i',
        [KEY_O]='o',[KEY_P]='p',[KEY_LEFTBRACE]='[',[KEY_RIGHTBRACE]=']',
        [KEY_A]='a',[KEY_S]='s',[KEY_D]='d',[KEY_F]='f',[KEY_G]='g',
        [KEY_H]='h',[KEY_J]='j',[KEY_K]='k',[KEY_L]='l',[KEY_SEMICOLON]=';',
        [KEY_APOSTROPHE]='\'',[KEY_GRAVE]='`',[KEY_BACKSLASH]='\\',
        [KEY_Z]='z',[KEY_X]='x',[KEY_C]='c',[KEY_V]='v',[KEY_B]='b',
        [KEY_N]='n',[KEY_M]='m',[KEY_COMMA]=',',[KEY_DOT]='.',[KEY_SLASH]='/',
        [KEY_SPACE]=' '
    };
    static const char map_hi[128] = {
        [KEY_1]='!',[KEY_2]='@',[KEY_3]='#',[KEY_4]='$',[KEY_5]='%',
        [KEY_6]='^',[KEY_7]='&',[KEY_8]='*',[KEY_9]='(',[KEY_0]=')',
        [KEY_MINUS]='_',[KEY_EQUAL]='+',[KEY_Q]='Q',[KEY_W]='W',[KEY_E]='E',
        [KEY_R]='R',[KEY_T]='T',[KEY_Y]='Y',[KEY_U]='U',[KEY_I]='I',
        [KEY_O]='O',[KEY_P]='P',[KEY_LEFTBRACE]='{',[KEY_RIGHTBRACE]='}',
        [KEY_A]='A',[KEY_S]='S',[KEY_D]='D',[KEY_F]='F',[KEY_G]='G',
        [KEY_H]='H',[KEY_J]='J',[KEY_K]='K',[KEY_L]='L',[KEY_SEMICOLON]=':',
        [KEY_APOSTROPHE]='"',[KEY_GRAVE]='~',[KEY_BACKSLASH]='|',
        [KEY_Z]='Z',[KEY_X]='X',[KEY_C]='C',[KEY_V]='V',[KEY_B]='B',
        [KEY_N]='N',[KEY_M]='M',[KEY_COMMA]='<',[KEY_DOT]='>',[KEY_SLASH]='?',
        [KEY_SPACE]=' '
    };
    if (code < 128) {
        char c = g_hw_shift ? map_hi[code] : map_lo[code];
        if (c) {
            if (g_hw_ctrl && c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
            else if (g_hw_ctrl && c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);
            send_pty(pty_fd, &c, 1);
        }
    }
}

static int spawn_shell(pid_t *out_pid) {
    struct winsize ws = { .ws_row = TERM_ROWS, .ws_col = TERM_COLS, .ws_xpixel = 0, .ws_ypixel = 0 };
    int master = -1;
    pid_t pid = forkpty(&master, NULL, NULL, &ws);
    if (pid < 0) return -1;
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        setenv("TERM", "vt100", 1);
        setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
        if (chdir("/") != 0) {}
        /* Always require local authentication via /bin/login; never fall back to a root shell */
        execl("/bin/login", "login", (char *)NULL);
        _exit(127);
    }
    int fl = fcntl(master, F_GETFL, 0);
    if (fl >= 0) fcntl(master, F_SETFL, fl | O_NONBLOCK);
    fcntl(master, F_SETFD, FD_CLOEXEC);
    *out_pid = pid;
    return master;
}

static int open_input_by_name(const char *substr) {
    DIR *d = opendir("/dev/input");
    if (!d) return -1;
    struct dirent *de;
    int found = -1;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        char name[128] = {0};
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) >= 0 && strstr(name, substr)) {
            found = fd;
            break;
        }
        close(fd);
    }
    closedir(d);
    return found;
}

static int open_hw_keyboards(int *fds, char paths[][300], int cur_cnt, int max_fds) {
    DIR *d = opendir("/dev/input");
    if (!d) return cur_cnt;
    struct dirent *de;
    int cnt = cur_cnt;
    while ((de = readdir(d)) != NULL && cnt < max_fds) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int already = 0;
        for (int i = 0; i < cnt; i++) {
            if (strcmp(paths[i], path) == 0) { already = 1; break; }
        }
        if (already) continue;
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        char name[128] = {0};
        ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        if (strstr(name, "sec_touchscreen") || strstr(name, "qpnp_pon") || strstr(name, "gpio_keys")) {
            close(fd);
            continue;
        }
        unsigned long keybits[(KEY_MAX + 63) / 64] = {0};
        if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) >= 0 &&
            (keybits[KEY_A / (8 * sizeof(unsigned long))] & (1UL << (KEY_A % (8 * sizeof(unsigned long)))))) {
            /* Grab keyboard exclusively so keystrokes never leak to hidden VT gettys */
            (void)ioctl(fd, EVIOCGRAB, 1);
            fds[cnt] = fd;
            snprintf(paths[cnt], 300, "%s", path);
            cnt++;
            continue;
        }
        close(fd);
    }
    closedir(d);
    return cnt;
}

int main(void) {
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    if (drm_init() != 0) return 1;
    term_clear_all();
    init_keyboard();
    update_status_text();
    render_status_bar();
    render_terminal();
    render_keyboard();
    drm_flush();

    pid_t sh_pid = -1;
    int pty_fd = spawn_shell(&sh_pid);
    if (pty_fd < 0) {
        drm_set_power(0);
        return 2;
    }

    int ts_fd  = open_input_by_name("sec_touchscreen");
    int pwr_fd = open_input_by_name("qpnp_pon");
    int vol_fd = open_input_by_name("gpio_keys");
    int kbd_fds[4] = {-1, -1, -1, -1};
    char kbd_paths[4][300];
    memset(kbd_paths, 0, sizeof(kbd_paths));
    int n_kbds = open_hw_keyboards(kbd_fds, kbd_paths, 0, 4);

    int cur_tx = 0, cur_ty = 0, touch_down_pending = 0, touch_active = 0;
    time_t last_status = mono_sec();
    time_t last_kbd_scan = last_status;

    while (!g_quit) {
        struct pollfd pfds[8];
        int nfds = 0;
        int idx_pty = nfds; pfds[nfds++] = (struct pollfd){ .fd = pty_fd, .events = POLLIN };
        int idx_ts  = -1; if (ts_fd >= 0)  { idx_ts  = nfds; pfds[nfds++] = (struct pollfd){ .fd = ts_fd,  .events = POLLIN }; }
        int idx_pwr = -1; if (pwr_fd >= 0) { idx_pwr = nfds; pfds[nfds++] = (struct pollfd){ .fd = pwr_fd, .events = POLLIN }; }
        int idx_vol = -1; if (vol_fd >= 0) { idx_vol = nfds; pfds[nfds++] = (struct pollfd){ .fd = vol_fd, .events = POLLIN }; }
        int idx_kbd[4] = {-1, -1, -1, -1};
        for (int i = 0; i < n_kbds; i++) {
            idx_kbd[i] = nfds;
            pfds[nfds++] = (struct pollfd){ .fd = kbd_fds[i], .events = POLLIN };
        }

        int pr = poll(pfds, (nfds_t)nfds, g_pressed_key >= 0 ? 120 : 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* Clear key press highlight after 120ms */
        if (pr == 0 && g_pressed_key >= 0) {
            g_pressed_key = -1;
            g_kbd_dirty = 1;
        }

        /* PTY output */
        if (pfds[idx_pty].revents & (POLLIN | POLLHUP)) {
            char buf[2048];
            ssize_t n = read(pty_fd, buf, sizeof(buf));
            if (n > 0) {
                term_feed(buf, (size_t)n);
            } else if (n == 0 || (n < 0 && errno != EAGAIN)) {
                close(pty_fd);
                pid_t reaped;
                while ((reaped = waitpid(-1, NULL, WNOHANG)) > 0) {
                    if (reaped == sh_pid) sh_pid = -1;
                }
                if (g_quit) { pty_fd = -1; break; }
                usleep(200000);
                term_feed("\r\n[shell exited - respawning]\r\n", 31);
                pty_fd = spawn_shell(&sh_pid);
                if (pty_fd < 0) break;
            }
        }

        /* Touchscreen events */
        if (idx_ts >= 0 && (pfds[idx_ts].revents & POLLIN)) {
            struct input_event ev;
            while (read(ts_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) cur_tx = ev.value;
                    else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) cur_ty = ev.value;
                    else if (ev.code == ABS_MT_TRACKING_ID) {
                        if (ev.value >= 0) { touch_down_pending = 1; touch_active = 1; }
                        else { touch_active = 0; g_pressed_key = -1; g_kbd_dirty = 1; }
                    }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    if (ev.value == 1 && !touch_active) { touch_down_pending = 1; touch_active = 1; }
                    else if (ev.value == 0) { touch_active = 0; g_pressed_key = -1; g_kbd_dirty = 1; }
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    if (touch_down_pending && g_screen_on) {
                        touch_down_pending = 0;
                        handle_touch_tap(cur_tx, cur_ty, pty_fd);
                    }
                }
            }
        }

        /* Power & Volume hardware buttons */
        if (idx_pwr >= 0 && (pfds[idx_pwr].revents & POLLIN)) {
            struct input_event ev;
            while (read(pwr_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY) handle_hw_key(ev.code, ev.value, pty_fd);
            }
        }
        if (idx_vol >= 0 && (pfds[idx_vol].revents & POLLIN)) {
            struct input_event ev;
            while (read(vol_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY) handle_hw_key(ev.code, ev.value, pty_fd);
            }
        }
        for (int i = 0; i < n_kbds; ) {
            if (idx_kbd[i] >= 0 && (pfds[idx_kbd[i]].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                (void)ioctl(kbd_fds[i], EVIOCGRAB, 0);
                close(kbd_fds[i]);
                for (int j = i; j < n_kbds - 1; j++) {
                    kbd_fds[j] = kbd_fds[j + 1];
                    memcpy(kbd_paths[j], kbd_paths[j + 1], sizeof(kbd_paths[j]));
                    idx_kbd[j] = idx_kbd[j + 1];
                }
                n_kbds--;
                kbd_fds[n_kbds] = -1;
                kbd_paths[n_kbds][0] = '\0';
                g_hw_shift = 0;
                g_hw_ctrl = 0;
                continue;
            }
            if (idx_kbd[i] >= 0 && (pfds[idx_kbd[i]].revents & POLLIN)) {
                struct input_event ev;
                ssize_t r;
                int dropped = 0;
                while ((r = read(kbd_fds[i], &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_KEY) handle_hw_key(ev.code, ev.value, pty_fd);
                }
                if (r < 0 && errno != EAGAIN && errno != EINTR) {
                    (void)ioctl(kbd_fds[i], EVIOCGRAB, 0);
                    close(kbd_fds[i]);
                    for (int j = i; j < n_kbds - 1; j++) {
                        kbd_fds[j] = kbd_fds[j + 1];
                        memcpy(kbd_paths[j], kbd_paths[j + 1], sizeof(kbd_paths[j]));
                        idx_kbd[j] = idx_kbd[j + 1];
                    }
                    n_kbds--;
                    kbd_fds[n_kbds] = -1;
                    kbd_paths[n_kbds][0] = '\0';
                    g_hw_shift = 0;
                    g_hw_ctrl = 0;
                    dropped = 1;
                }
                if (dropped) continue;
            }
            i++;
        }

        /* Periodically reap exited children and rescan for hotplugged USB/BT keyboards */
        pid_t reaped;
        while ((reaped = waitpid(-1, NULL, WNOHANG)) > 0) {
            if (reaped == sh_pid) sh_pid = -1;
        }
        time_t now = mono_sec();
        if (now - last_kbd_scan >= 3) {
            last_kbd_scan = now;
            if (n_kbds < 4) {
                n_kbds = open_hw_keyboards(kbd_fds, kbd_paths, n_kbds, 4);
            }
        }
        int status_dirty = 0;
        if (g_screen_on && now - last_status >= 5) {
            last_status = now;
            update_status_text();
            status_dirty = 1;
        }

        if (g_screen_on && (g_term_dirty || g_kbd_dirty || status_dirty)) {
            if (status_dirty) render_status_bar();
            if (g_term_dirty) render_terminal();
            if (g_kbd_dirty)  render_keyboard();
            drm_flush();
        }
    }

    drm_set_power(0);
    if (pty_fd >= 0) close(pty_fd);
    if (sh_pid > 0) kill(sh_pid, SIGHUP);
    if (g_fb) munmap(g_fb, g_fb_size);
    if (g_drm_fd >= 0) close(g_drm_fd);
    return 0;
}
