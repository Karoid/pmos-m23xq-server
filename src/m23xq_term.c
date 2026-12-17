/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * m23xq_term.c - Native DRM/KMS UTF-8 Terminal + Korean/English (2-Bulsik)
 *                Touch Keyboard + Notch/Corner-Safe Status Bar for Galaxy Buddy2 (m23xq)
 *
 * Claude Code / Modern TUI features:
 *  - Notch & rounded-corner safe status bar (y=0..102, 58px L/R insets, center notch clear)
 *  - Full UTF-8 + GNU Unifont BMP bitmap rendering (57,084 glyphs incl. Hangul & box-drawing)
 *  - VT100 deferred wrap (DECAWM), DECSTBM scroll regions (CSI r), cursor show/hide (?25h/l),
 *    synchronized output (?2026h/l), alternate screen (?1049h/l), TrueColor & 256-color + dim SGR,
 *    strict private CSI prefix handling (?/>/</=), and OSC 11;? / CSI c query responses
 *  - Full Korean 2-Bulsik IME on both touch (한/영) and USB/BT keyboards (RightAlt/Shift+Space)
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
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

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) { (void)s; g_quit = 1; }

/* ===== Unifont BMP Table (/usr/share/m23xq-term/unifont_bmp.bin) ===== */
#define UNIFONT_PATH   "/usr/share/m23xq-term/unifont_bmp.bin"
#define UNIFONT_SIZE   (65536 + 65536 * 32)
static const char *g_font_path = UNIFONT_PATH;
static const uint8_t *g_uni_widths = NULL;
static const uint8_t *g_uni_glyphs = NULL;
static void *g_uni_map = MAP_FAILED;

static char g_autologin_user[33] = "";
static int  g_inet_probe = 1;

static void unifont_init(void) {
    int fd = open(g_font_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= (off_t)UNIFONT_SIZE) {
        g_uni_map = mmap(NULL, UNIFONT_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
        if (g_uni_map != MAP_FAILED) {
            g_uni_widths = (const uint8_t *)g_uni_map;
            g_uni_glyphs = g_uni_widths + 65536;
        }
    }
    close(fd);
}

static int is_wide_cp(uint32_t cp) {
    if (cp >= 0x1100 && cp <= 0x115F) return 1;
    if (cp >= 0x2E80 && cp <= 0x303E) return 1;
    if (cp >= 0x3041 && cp <= 0x33FF) return 1;
    if (cp >= 0x3400 && cp <= 0x4DBF) return 1;
    if (cp >= 0x4E00 && cp <= 0x9FFF) return 1;
    if (cp >= 0xA960 && cp <= 0xA97C) return 1;
    if (cp >= 0xAC00 && cp <= 0xD7A3) return 1;
    if (cp >= 0xF900 && cp <= 0xFAFF) return 1;
    if (cp >= 0xFE10 && cp <= 0xFE6F) return 1;
    if (cp >= 0xFF00 && cp <= 0xFF60) return 1;
    if (cp >= 0xFFE0 && cp <= 0xFFE6) return 1;
    return 0;
}

/* ===== DRM / KMS Dumb Framebuffer State ===== */
static int g_drm_fd = -1;
static uint32_t g_conn_id = 0, g_crtc_id = 0, g_fb_id = 0, g_handle = 0;
static uint32_t g_width = 1080, g_height = 2408, g_pitch = 0;
static uint64_t g_fb_size = 0;
static uint32_t *g_fb = NULL;
static struct drm_mode_modeinfo g_mode;
static int g_screen_on = 1;
static int g_brightness = 180;
static int g_pty_fd = -1;

static void write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, val, strlen(val)) < 0) {}
        close(fd);
    }
}

static void set_backlight(int level) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", level);
    write_sysfs("/sys/class/backlight/panel0-backlight/brightness", buf);
    write_sysfs("/sys/class/backlight/panel/brightness", buf);
}

static void drm_flush(void) {
    if (g_drm_fd < 0 || !g_fb_id || !g_screen_on) return;
    struct drm_mode_fb_dirty_cmd dirty;
    memset(&dirty, 0, sizeof(dirty));
    dirty.fb_id = g_fb_id;
    ioctl(g_drm_fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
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
        if (ioctl(g_drm_fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) {
            perror("DRM_IOCTL_MODE_SETCRTC(on)");
            return -1;
        }
        g_screen_on = 1;
        set_backlight(g_brightness);
        drm_flush();
        usleep(350000);
        set_backlight(g_brightness);
        drm_flush();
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
    uint32_t n_conns = res.count_connectors > 32 ? 32 : res.count_connectors;
    uint32_t n_crtcs = res.count_crtcs > 32 ? 32 : res.count_crtcs;

    for (uint32_t i = 0; i < n_conns; i++) {
        struct drm_mode_get_connector conn;
        memset(&conn, 0, sizeof(conn));
        conn.connector_id = conns[i];
        if (ioctl(g_drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;
        if (conn.connection != 1 || conn.count_modes == 0) continue;

        struct drm_mode_modeinfo modes[16];
        uint32_t c_encs[16] = {0}, props[32] = {0};
        uint64_t prop_vals[32] = {0};
        memset(modes, 0, sizeof(modes));
        conn.modes_ptr       = (uint64_t)(uintptr_t)modes;
        conn.encoders_ptr    = (uint64_t)(uintptr_t)c_encs;
        conn.props_ptr       = (uint64_t)(uintptr_t)props;
        conn.prop_values_ptr = (uint64_t)(uintptr_t)prop_vals;
        if (conn.count_modes > 16) conn.count_modes = 16;
        if (conn.count_encoders > 16) conn.count_encoders = 16;
        if (conn.count_props > 32) conn.count_props = 32;
        if (ioctl(g_drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;
        uint32_t n_modes = conn.count_modes > 16 ? 16 : conn.count_modes;
        uint32_t n_c_encs = conn.count_encoders > 16 ? 16 : conn.count_encoders;
        if (n_modes == 0) continue;

        g_conn_id = conn.connector_id;
        g_mode = modes[0];
        for (uint32_t m = 0; m < n_modes; m++) {
            if (strstr(modes[m].name, "x60x") != NULL) {
                g_mode = modes[m];
                break;
            }
        }
        g_width = g_mode.hdisplay;
        g_height = g_mode.vdisplay;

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

    struct drm_mode_fb_cmd fbcmd;
    memset(&fbcmd, 0, sizeof(fbcmd));
    fbcmd.width = g_width;
    fbcmd.height = g_height;
    fbcmd.pitch = g_pitch;
    fbcmd.bpp = 32;
    fbcmd.depth = 24;
    fbcmd.handle = g_handle;
    if (ioctl(g_drm_fd, DRM_IOCTL_MODE_ADDFB, &fbcmd) < 0) {
        perror("DRM_IOCTL_MODE_ADDFB");
        return -1;
    }
    g_fb_id = fbcmd.fb_id;

    struct drm_mode_map_dumb mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.handle = g_handle;
    if (ioctl(g_drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        perror("DRM_IOCTL_MODE_MAP_DUMB");
        return -1;
    }
    g_fb = mmap(NULL, g_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_drm_fd, (off_t)mreq.offset);
    if (g_fb == MAP_FAILED) {
        perror("mmap fb");
        g_fb = NULL;
        return -1;
    }
    memset(g_fb, 0, g_fb_size);
    return drm_set_power(1);
}

/* ===== 2D Drawing & Unicode Glyph Rendering ===== */
static void fill_rect(int x, int y, int w, int h, uint32_t col) {
    if (!g_fb) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)g_width) w = (int)g_width - x;
    if (y + h > (int)g_height) h = (int)g_height - y;
    if (w <= 0 || h <= 0) return;
    size_t stride = g_pitch / 4;
    for (int row = y; row < y + h; row++) {
        uint32_t *dst = g_fb + (size_t)row * stride + (size_t)x;
        for (int i = 0; i < w; i++) dst[i] = col;
    }
}

static void draw_rect_border(int x, int y, int w, int h, int t, uint32_t col) {
    fill_rect(x, y, w, t, col);
    fill_rect(x, y + h - t, w, t, col);
    fill_rect(x, y, t, h, col);
    fill_rect(x + w - t, y, t, h, col);
}

static uint32_t blend_dim(uint32_t fg, uint32_t bg) {
    uint32_t fr = (fg >> 16) & 0xFF, fg_ = (fg >> 8) & 0xFF, fb = fg & 0xFF;
    uint32_t br = (bg >> 16) & 0xFF, bg_ = (bg >> 8) & 0xFF, bb = bg & 0xFF;
    uint32_t r = (fr * 55 + br * 45) / 100;
    uint32_t g = (fg_ * 55 + bg_ * 45) / 100;
    uint32_t b = (fb * 55 + bb * 45) / 100;
    return 0xFF000000U | (r << 16) | (g << 8) | b;
}

static void draw_glyph(int x, int y, uint32_t cp, int scale, uint32_t fg, uint32_t bg, int opaque, int target_cols) {
    if (cp >= 32 && cp < 127) {
        const uint8_t *g = font8x16[cp - 32];
        for (int r = 0; r < 16; r++) {
            uint8_t bits = g[r];
            for (int c = 0; c < 8; c++) {
                int set = (bits & (0x80 >> c)) != 0;
                if (set || opaque) {
                    fill_rect(x + c * scale, y + r * scale, scale, scale, set ? fg : bg);
                }
            }
        }
        return;
    }
    if (g_uni_widths && cp < 65536 && g_uni_widths[cp] != 0) {
        uint8_t uw = g_uni_widths[cp];
        const uint8_t *g = g_uni_glyphs + (size_t)cp * 32;
        if (uw == 1) {
            for (int r = 0; r < 16; r++) {
                uint8_t bits = g[r];
                for (int c = 0; c < 8; c++) {
                    int set = (bits & (0x80 >> c)) != 0;
                    if (set || opaque) {
                        fill_rect(x + c * scale, y + r * scale, scale, scale, set ? fg : bg);
                    }
                }
            }
            if (target_cols == 2 && opaque) {
                fill_rect(x + 8 * scale, y, 8 * scale, 16 * scale, bg);
            }
            return;
        } else if (uw == 2) {
            if (target_cols == 1) {
                for (int r = 0; r < 16; r++) {
                    uint16_t bits = ((uint16_t)g[r * 2] << 8) | g[r * 2 + 1];
                    for (int c = 0; c < 8; c++) {
                        int set = ((bits & (0xC000 >> (c * 2))) != 0);
                        if (set || opaque) {
                            fill_rect(x + c * scale, y + r * scale, scale, scale, set ? fg : bg);
                        }
                    }
                }
            } else {
                for (int r = 0; r < 16; r++) {
                    uint16_t bits = ((uint16_t)g[r * 2] << 8) | g[r * 2 + 1];
                    for (int c = 0; c < 16; c++) {
                        int set = (bits & (0x8000 >> c)) != 0;
                        if (set || opaque) {
                            fill_rect(x + c * scale, y + r * scale, scale, scale, set ? fg : bg);
                        }
                    }
                }
            }
            return;
        }
    }
    draw_glyph(x, y, '?', scale, fg, bg, opaque, 1);
    if (target_cols == 2 && opaque) fill_rect(x + 8 * scale, y, 8 * scale, 16 * scale, bg);
}

static void draw_str_utf8(int x, int y, const char *s, int scale, uint32_t fg, uint32_t bg, int opaque) {
    int cx = x;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = '?';
        if (*p < 0x80) { cp = *p++; }
        else if ((*p & 0xE0) == 0xC0 && p[1]) { cp = ((*p & 0x1F) << 6) | (p[1] & 0x3F); p += 2; }
        else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) { cp = ((*p & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
        else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) { cp = ((*p & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); p += 4; }
        else { p++; }
        int w = is_wide_cp(cp) ? 2 : 1;
        draw_glyph(cx, y, cp, scale, fg, bg, opaque, w);
        cx += 8 * scale * w;
    }
}

static int utf8_display_cols(const char *s) {
    int cols = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = 0;
        if (*p < 0x80) { cp = *p++; }
        else if ((*p & 0xE0) == 0xC0 && p[1]) { cp = ((*p & 0x1F) << 6) | (p[1] & 0x3F); p += 2; }
        else if ((*p & 0xF0) == 0xE0 && p[1] && p[2]) { cp = ((*p & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
        else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3]) { cp = ((*p & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); p += 4; }
        else { p++; }
        cols += is_wide_cp(cp) ? 2 : 1;
    }
    return cols;
}

/* ===== PTY Helper ===== */
static void send_pty(int pty_fd, const char *s, size_t n) {
    if (pty_fd >= 0 && n > 0) {
        if (write(pty_fd, s, n) < 0) {}
    }
}

/* ===== Terminal Emulator (66 cols x 43 rows @ scale 2, safely below 102px notch bar) ===== */
#define BAR_H      102
#define TERM_SCALE 2
#define CELL_W     (8 * TERM_SCALE)   /* 16 px */
#define CELL_H     (16 * TERM_SCALE)  /* 32 px */
#define TERM_X0    12
#define TERM_Y0    112
#define TERM_COLS  66
#define TERM_ROWS  43

#define DEF_BG     0xFF10141A
#define DEF_FG     0xFFECEFF4

static const uint32_t ANSI16[16] = {
    0xFF10141A, 0xFFE06C75, 0xFF98C379, 0xFFE5C07B,
    0xFF61AFEF, 0xFFC678DD, 0xFF56B6C2, 0xFFABB2BF,
    0xFF5C6370, 0xFFFF7A85, 0xFFB5E890, 0xFFFFD68A,
    0xFF7CC4FF, 0xFFE091FF, 0xFF7ADBE6, 0xFFFFFFFF
};

static uint32_t xterm256_to_rgb(int idx) {
    if (idx < 0) idx = 0;
    if (idx < 16) return ANSI16[idx];
    if (idx < 232) {
        int n = idx - 16;
        int b = n % 6; n /= 6;
        int g = n % 6; n /= 6;
        int r = n % 6;
        uint32_t rv = r ? (uint32_t)(55 + r * 40) : 0;
        uint32_t gv = g ? (uint32_t)(55 + g * 40) : 0;
        uint32_t bv = b ? (uint32_t)(55 + b * 40) : 0;
        return 0xFF000000U | (rv << 16) | (gv << 8) | bv;
    }
    if (idx < 256) {
        uint32_t v = (uint32_t)(8 + (idx - 232) * 10);
        return 0xFF000000U | (v << 16) | (v << 8) | v;
    }
    return DEF_FG;
}

typedef struct {
    uint32_t cp;
    uint32_t fg;
    uint32_t bg;
    uint8_t  width; /* 1=normal, 2=wide lead, 0=wide trail */
} cell_t;

static cell_t g_cells[TERM_ROWS][TERM_COLS];
static cell_t g_alt_cells[TERM_ROWS][TERM_COLS];
static int g_in_alt = 0;
static int g_saved_cx = 0, g_saved_cy = 0;
static int g_alt_saved_cx = 0, g_alt_saved_cy = 0;
static int g_cx = 0, g_cy = 0;
static int g_scroll_top = 0, g_scroll_bot = TERM_ROWS - 1;
static int g_wrap_pending = 0;
static int g_cursor_visible = 1;
static int g_sync_update = 0;
static uint32_t g_cur_fg = DEF_FG, g_cur_bg = DEF_BG;
static int g_cur_bold = 0, g_cur_dim = 0, g_cur_rev = 0;
static int g_esc_state = 0; /* 0=normal, 1=ESC, 2=CSI, 3=OSC, 4=charset, 5=OSC_ESC */
static char g_csi_buf[128];
static int g_csi_len = 0;
static char g_osc_buf[128];
static int g_osc_len = 0;
static int g_term_dirty = 1;

static uint32_t g_u8_cp = 0;
static int g_u8_rem = 0;

static void term_clamp_cursor(void) {
    if (g_cy < 0) g_cy = 0;
    if (g_cy >= TERM_ROWS) g_cy = TERM_ROWS - 1;
    if (g_cx < 0) g_cx = 0;
    if (g_cx >= TERM_COLS) g_cx = TERM_COLS - 1;
}

static void term_clear_row(int r) {
    if (r < 0 || r >= TERM_ROWS) return;
    for (int c = 0; c < TERM_COLS; c++) {
        g_cells[r][c] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
    }
}

static void term_clear_all(void) {
    for (int r = 0; r < TERM_ROWS; r++) term_clear_row(r);
    g_cx = 0; g_cy = 0;
    g_wrap_pending = 0;
    g_scroll_top = 0;
    g_scroll_bot = TERM_ROWS - 1;
    g_term_dirty = 1;
}

static void term_scroll_region_up(int top, int bot, int n) {
    if (top < 0) top = 0;
    if (bot >= TERM_ROWS) bot = TERM_ROWS - 1;
    if (top > bot || n <= 0) return;
    int span = bot - top + 1;
    if (n >= span) {
        for (int r = top; r <= bot; r++) term_clear_row(r);
    } else {
        memmove(&g_cells[top][0], &g_cells[top + n][0], sizeof(g_cells[0]) * (size_t)(span - n));
        for (int r = bot - n + 1; r <= bot; r++) term_clear_row(r);
    }
    g_term_dirty = 1;
}

static void term_scroll_region_down(int top, int bot, int n) {
    if (top < 0) top = 0;
    if (bot >= TERM_ROWS) bot = TERM_ROWS - 1;
    if (top > bot || n <= 0) return;
    int span = bot - top + 1;
    if (n >= span) {
        for (int r = top; r <= bot; r++) term_clear_row(r);
    } else {
        memmove(&g_cells[top + n][0], &g_cells[top][0], sizeof(g_cells[0]) * (size_t)(span - n));
        for (int r = top; r < top + n; r++) term_clear_row(r);
    }
    g_term_dirty = 1;
}

static void term_newline(void) {
    g_wrap_pending = 0;
    if (g_cy == g_scroll_bot) {
        term_scroll_region_up(g_scroll_top, g_scroll_bot, 1);
    } else if (g_cy < TERM_ROWS - 1) {
        g_cy++;
    }
}

static void term_handle_osc(void) {
    g_osc_buf[g_osc_len] = '\0';
    if (strcmp(g_osc_buf, "11;?") == 0) {
        /* Report dark background color so Claude Code immediately picks dark theme */
        const char *reply = "\x1b]11;rgb:1010/1414/1a1a\x07";
        send_pty(g_pty_fd, reply, strlen(reply));
    } else if (strcmp(g_osc_buf, "10;?") == 0) {
        const char *reply = "\x1b]10;rgb:ecec/efef/f4f4\x07";
        send_pty(g_pty_fd, reply, strlen(reply));
    }
}

static void term_put_cp(uint32_t cp) {
    int w = is_wide_cp(cp) ? 2 : 1;
    if (g_wrap_pending) {
        g_wrap_pending = 0;
        g_cx = 0;
        term_newline();
    }
    term_clamp_cursor();
    if (w == 2 && g_cx >= TERM_COLS - 1) {
        g_cells[g_cy][g_cx] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
        g_cx = 0;
        term_newline();
    }
    uint32_t fg = g_cur_fg;
    uint32_t bg = g_cur_bg;
    if (g_cur_dim) fg = blend_dim(fg, bg);
    if (g_cur_rev) { uint32_t t = fg; fg = bg; bg = t; }

    if (g_cells[g_cy][g_cx].width == 0 && g_cx > 0) {
        g_cells[g_cy][g_cx - 1].cp = ' ';
        g_cells[g_cy][g_cx - 1].width = 1;
    }
    if (w == 1 && g_cells[g_cy][g_cx].width == 2 && g_cx + 1 < TERM_COLS) {
        g_cells[g_cy][g_cx + 1].cp = ' ';
        g_cells[g_cy][g_cx + 1].width = 1;
    }

    g_cells[g_cy][g_cx] = (cell_t){ cp, fg, bg, (uint8_t)w };
    if (w == 2 && g_cx + 1 < TERM_COLS) {
        if (g_cells[g_cy][g_cx + 1].width == 2 && g_cx + 2 < TERM_COLS) {
            g_cells[g_cy][g_cx + 2].cp = ' ';
            g_cells[g_cy][g_cx + 2].width = 1;
        }
        g_cells[g_cy][g_cx + 1] = (cell_t){ 0, fg, bg, 0 };
    }

    if (g_cx + w >= TERM_COLS) {
        g_cx = TERM_COLS - 1;
        g_wrap_pending = 1;
    } else {
        g_cx += w;
    }
    g_term_dirty = 1;
}

static void term_handle_csi(char cmd) {
    int params[16] = {0};
    int nparams = 0;
    char *p = g_csi_buf;
    char priv = 0;
    if (*p == '?' || *p == '>' || *p == '<' || *p == '=') {
        priv = *p++;
    }
    while (*p && nparams < 16) {
        if (*p >= '0' && *p <= '9') {
            int val = 0;
            while (*p >= '0' && *p <= '9') {
                val = val * 10 + (*p - '0');
                if (val > 9999) val = 9999;
                p++;
            }
            params[nparams++] = val;
        }
        if (*p == ';' || *p == ':') {
            if (nparams == 0 && nparams < 16) nparams = 1;
            p++;
        } else {
            break;
        }
    }
    int p0 = (nparams > 0) ? params[0] : 0;
    int p1 = (nparams > 1) ? params[1] : 0;
    term_clamp_cursor();

    /* Strict private CSI isolation: NEVER fall through to standard commands (fixes ESC[<u, ESC[>4m, ESC[>0q!) */
    if (priv != 0) {
        if (priv == '?' && (cmd == 'h' || cmd == 'l')) {
            for (int i = 0; i < nparams; i++) {
                int m = params[i];
                if (m == 25) {
                    g_cursor_visible = (cmd == 'h');
                    g_term_dirty = 1;
                } else if (m == 2026) {
                    g_sync_update = (cmd == 'h');
                } else if (m == 1049 || m == 47 || m == 1047) {
                    if (cmd == 'h' && !g_in_alt) {
                        memcpy(g_alt_cells, g_cells, sizeof(g_cells));
                        g_alt_saved_cx = g_cx; g_alt_saved_cy = g_cy;
                        g_in_alt = 1;
                        term_clear_all();
                    } else if (cmd == 'l' && g_in_alt) {
                        memcpy(g_cells, g_alt_cells, sizeof(g_cells));
                        g_cx = g_alt_saved_cx; g_cy = g_alt_saved_cy;
                        g_in_alt = 0;
                        g_scroll_top = 0; g_scroll_bot = TERM_ROWS - 1;
                        g_wrap_pending = 0;
                        term_clamp_cursor();
                        g_term_dirty = 1;
                    }
                }
            }
        }
        return;
    }

    switch (cmd) {
        case 'H': case 'f':
            g_cy = (p0 > 0 ? p0 - 1 : 0);
            g_cx = (p1 > 0 ? p1 - 1 : 0);
            g_wrap_pending = 0;
            term_clamp_cursor();
            break;
        case 'A': g_cy -= (p0 > 0 ? p0 : 1); g_wrap_pending = 0; term_clamp_cursor(); break;
        case 'B': g_cy += (p0 > 0 ? p0 : 1); g_wrap_pending = 0; term_clamp_cursor(); break;
        case 'C': g_cx += (p0 > 0 ? p0 : 1); g_wrap_pending = 0; term_clamp_cursor(); break;
        case 'D': g_cx -= (p0 > 0 ? p0 : 1); g_wrap_pending = 0; term_clamp_cursor(); break;
        case 'E': g_cy += (p0 > 0 ? p0 : 1); g_cx = 0; g_wrap_pending = 0; term_clamp_cursor(); break;
        case 'F': g_cy -= (p0 > 0 ? p0 : 1); g_cx = 0; g_wrap_pending = 0; term_clamp_cursor(); break;
        case 'G': g_cx = (p0 > 0 ? p0 - 1 : 0); g_wrap_pending = 0; term_clamp_cursor(); break;
        case 'd': g_cy = (p0 > 0 ? p0 - 1 : 0); g_wrap_pending = 0; term_clamp_cursor(); break;
        case 's': g_saved_cx = g_cx; g_saved_cy = g_cy; break;
        case 'u': g_cx = g_saved_cx; g_cy = g_saved_cy; g_wrap_pending = 0; term_clamp_cursor(); break;
        case 'r': {
            int top = (p0 > 0) ? (p0 - 1) : 0;
            int bot = (p1 > 0) ? (p1 - 1) : (TERM_ROWS - 1);
            if (top < 0) top = 0;
            if (bot >= TERM_ROWS) bot = TERM_ROWS - 1;
            if (top < bot) {
                g_scroll_top = top;
                g_scroll_bot = bot;
            } else {
                g_scroll_top = 0;
                g_scroll_bot = TERM_ROWS - 1;
            }
            g_cx = 0; g_cy = 0; g_wrap_pending = 0;
            break;
        }
        case 'S': term_scroll_region_up(g_scroll_top, g_scroll_bot, p0 > 0 ? p0 : 1); break;
        case 'T': term_scroll_region_down(g_scroll_top, g_scroll_bot, p0 > 0 ? p0 : 1); break;
        case 'J':
            if (p0 == 2 || p0 == 3) {
                for (int r = 0; r < TERM_ROWS; r++) term_clear_row(r);
            } else if (p0 == 0) {
                for (int c = g_cx; c < TERM_COLS; c++) g_cells[g_cy][c] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
                for (int r = g_cy + 1; r < TERM_ROWS; r++) term_clear_row(r);
            } else if (p0 == 1) {
                for (int r = 0; r < g_cy; r++) term_clear_row(r);
                for (int c = 0; c <= g_cx && c < TERM_COLS; c++) g_cells[g_cy][c] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
            }
            break;
        case 'K':
            if (p0 == 0) {
                for (int c = g_cx; c < TERM_COLS; c++) g_cells[g_cy][c] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
            } else if (p0 == 1) {
                for (int c = 0; c <= g_cx && c < TERM_COLS; c++) g_cells[g_cy][c] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
            } else if (p0 == 2) {
                term_clear_row(g_cy);
            }
            break;
        case 'X': {
            int n = (p0 > 0 ? p0 : 1);
            for (int c = g_cx; c < TERM_COLS && c < g_cx + n; c++) g_cells[g_cy][c] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
            break;
        }
        case 'P': {
            int n = (p0 > 0 ? p0 : 1);
            if (n > TERM_COLS - g_cx) n = TERM_COLS - g_cx;
            if (n > 0) {
                memmove(&g_cells[g_cy][g_cx], &g_cells[g_cy][g_cx + n], sizeof(cell_t) * (size_t)(TERM_COLS - g_cx - n));
                for (int c = TERM_COLS - n; c < TERM_COLS; c++) g_cells[g_cy][c] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
            }
            break;
        }
        case '@': {
            int n = (p0 > 0 ? p0 : 1);
            if (n > TERM_COLS - g_cx) n = TERM_COLS - g_cx;
            if (n > 0) {
                memmove(&g_cells[g_cy][g_cx + n], &g_cells[g_cy][g_cx], sizeof(cell_t) * (size_t)(TERM_COLS - g_cx - n));
                for (int c = g_cx; c < g_cx + n; c++) g_cells[g_cy][c] = (cell_t){ ' ', DEF_FG, DEF_BG, 1 };
            }
            break;
        }
        case 'L':
            if (g_cy >= g_scroll_top && g_cy <= g_scroll_bot)
                term_scroll_region_down(g_cy, g_scroll_bot, p0 > 0 ? p0 : 1);
            break;
        case 'M':
            if (g_cy >= g_scroll_top && g_cy <= g_scroll_bot)
                term_scroll_region_up(g_cy, g_scroll_bot, p0 > 0 ? p0 : 1);
            break;
        case 'c':
            if (p0 == 0) {
                const char *da = "\x1b[?62;22c";
                send_pty(g_pty_fd, da, strlen(da));
            }
            break;
        case 'n':
            if (p0 == 6) {
                char dsr[32];
                int len = snprintf(dsr, sizeof(dsr), "\x1b[%d;%dR", g_cy + 1, g_cx + 1);
                if (len > 0) send_pty(g_pty_fd, dsr, (size_t)len);
            }
            break;
        case 'm':
            if (nparams == 0) { g_cur_fg = DEF_FG; g_cur_bg = DEF_BG; g_cur_bold = 0; g_cur_dim = 0; g_cur_rev = 0; }
            for (int i = 0; i < nparams; i++) {
                int v = params[i];
                if (v == 0) { g_cur_fg = DEF_FG; g_cur_bg = DEF_BG; g_cur_bold = 0; g_cur_dim = 0; g_cur_rev = 0; }
                else if (v == 1) g_cur_bold = 1;
                else if (v == 2) g_cur_dim = 1;
                else if (v == 22) { g_cur_bold = 0; g_cur_dim = 0; }
                else if (v == 7) g_cur_rev = 1;
                else if (v == 27) g_cur_rev = 0;
                else if (v >= 30 && v <= 37) g_cur_fg = ANSI16[(v - 30) + (g_cur_bold ? 8 : 0)];
                else if (v == 39) g_cur_fg = DEF_FG;
                else if (v >= 40 && v <= 47) g_cur_bg = ANSI16[v - 40];
                else if (v == 49) g_cur_bg = DEF_BG;
                else if (v >= 90 && v <= 97) g_cur_fg = ANSI16[v - 90 + 8];
                else if (v >= 100 && v <= 107) g_cur_bg = ANSI16[v - 100 + 8];
                else if (v == 38 && i + 2 < nparams && params[i + 1] == 5) {
                    g_cur_fg = xterm256_to_rgb(params[i + 2]);
                    i += 2;
                } else if (v == 48 && i + 2 < nparams && params[i + 1] == 5) {
                    g_cur_bg = xterm256_to_rgb(params[i + 2]);
                    i += 2;
                } else if (v == 38 && i + 4 < nparams && params[i + 1] == 2) {
                    uint32_t r = (uint32_t)(params[i + 2] & 0xFF);
                    uint32_t g = (uint32_t)(params[i + 3] & 0xFF);
                    uint32_t b = (uint32_t)(params[i + 4] & 0xFF);
                    g_cur_fg = 0xFF000000U | (r << 16) | (g << 8) | b;
                    i += 4;
                } else if (v == 48 && i + 4 < nparams && params[i + 1] == 2) {
                    uint32_t r = (uint32_t)(params[i + 2] & 0xFF);
                    uint32_t g = (uint32_t)(params[i + 3] & 0xFF);
                    uint32_t b = (uint32_t)(params[i + 4] & 0xFF);
                    g_cur_bg = 0xFF000000U | (r << 16) | (g << 8) | b;
                    i += 4;
                }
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
            else if (c == ']') { g_esc_state = 3; g_osc_len = 0; g_osc_buf[0] = '\0'; }
            else if (c == '(' || c == ')') { g_esc_state = 4; }
            else if (c == 'M') {
                g_wrap_pending = 0;
                if (g_cy == g_scroll_top) term_scroll_region_down(g_scroll_top, g_scroll_bot, 1);
                else if (g_cy > 0) g_cy--;
                g_esc_state = 0; g_term_dirty = 1;
            }
            else if (c == '7') { g_saved_cx = g_cx; g_saved_cy = g_cy; g_esc_state = 0; }
            else if (c == '8') { g_cx = g_saved_cx; g_cy = g_saved_cy; g_wrap_pending = 0; term_clamp_cursor(); g_esc_state = 0; }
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
            if (c == '\007') {
                term_handle_osc();
                g_esc_state = 0;
            } else if (c == 0x1B) {
                g_esc_state = 5;
            } else if (g_osc_len < (int)sizeof(g_osc_buf) - 1) {
                g_osc_buf[g_osc_len++] = (char)c;
            }
            continue;
        } else if (g_esc_state == 5) {
            if (c == '\\') {
                term_handle_osc();
                g_esc_state = 0;
            } else {
                g_esc_state = 0;
            }
            continue;
        } else if (g_esc_state == 4) {
            g_esc_state = 0;
            continue;
        }

        if (g_u8_rem > 0) {
            if ((c & 0xC0) == 0x80) {
                g_u8_cp = (g_u8_cp << 6) | (c & 0x3F);
                g_u8_rem--;
                if (g_u8_rem == 0) term_put_cp(g_u8_cp);
                continue;
            } else {
                g_u8_rem = 0;
            }
        }

        if (c == 0x1B) { g_esc_state = 1; continue; }
        if (c == '\r') { g_cx = 0; g_wrap_pending = 0; g_term_dirty = 1; continue; }
        if (c == '\n') { term_newline(); g_term_dirty = 1; continue; }
        if (c == '\b' || c == 0x7F) {
            g_wrap_pending = 0;
            if (g_cx > 0) g_cx--;
            g_term_dirty = 1;
            continue;
        }
        if (c == '\t') {
            g_wrap_pending = 0;
            g_cx = (g_cx + 8) & ~7;
            if (g_cx >= TERM_COLS) { g_cx = TERM_COLS - 1; }
            g_term_dirty = 1;
            continue;
        }
        if (c < 32) continue;

        if (c < 0x80) {
            term_put_cp((uint32_t)c);
        } else if ((c & 0xE0) == 0xC0) {
            g_u8_cp = c & 0x1F; g_u8_rem = 1;
        } else if ((c & 0xF0) == 0xE0) {
            g_u8_cp = c & 0x0F; g_u8_rem = 2;
        } else if ((c & 0xF8) == 0xF0) {
            g_u8_cp = c & 0x07; g_u8_rem = 3;
        }
    }
}

static void render_terminal(void) {
    fill_rect(0, BAR_H + 2, (int)g_width, 1548 - (BAR_H + 2), DEF_BG);
    for (int r = 0; r < TERM_ROWS; r++) {
        int py = TERM_Y0 + r * CELL_H;
        for (int c = 0; c < TERM_COLS; c++) {
            cell_t cell = g_cells[r][c];
            if (cell.width == 0) continue;
            int is_cur = g_cursor_visible && (r == g_cy && (c == g_cx || (cell.width == 2 && c + 1 == g_cx)));
            uint32_t fg = is_cur ? DEF_BG : cell.fg;
            uint32_t bg = is_cur ? 0xFF98C379 : cell.bg;
            draw_glyph(TERM_X0 + c * CELL_W, py, cell.cp ? cell.cp : ' ', TERM_SCALE, fg, bg, 1, cell.width);
        }
    }
    g_term_dirty = 0;
}

/* ===== Notch & Rounded-Corner Safe Status Bar (y=0..102, 58px L/R insets, center notch clear) ===== */
static char g_ip_text[32] = "no-wifi";
static char g_time_text[16] = "--:--";
static char g_bat_text[24] = "--%";
static int  g_inet_ok = 0;
static int  g_bat_pct = -1;
static int  g_bat_chg = 0;
static time_t g_last_inet_check = 0;

static int probe_tcp(const char *ip_str, uint16_t port, int timeout_ms) {
    int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s < 0) return 0;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (inet_pton(AF_INET, ip_str, &sa.sin_addr) != 1) { close(s); return 0; }
    int rc = connect(s, (struct sockaddr *)&sa, sizeof(sa));
    if (rc == 0) { close(s); return 1; }
    if (errno != EINPROGRESS) { close(s); return 0; }
    struct pollfd pfd = { .fd = s, .events = POLLOUT };
    int pr = poll(&pfd, 1, timeout_ms);
    int ok = 0;
    if (pr > 0 && (pfd.revents & POLLOUT)) {
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) ok = 1;
    }
    close(s);
    return ok;
}

static void update_status_text(void) {
    char ip[32] = "no-wifi";
    FILE *fp = popen("ip -4 -o addr show wlan0 2>/dev/null | awk '{split($4,a,\"/\"); print a[1]; exit}'", "r");
    if (fp) {
        if (fgets(ip, sizeof(ip), fp)) {
            char *nl = strchr(ip, '\n');
            if (nl) *nl = '\0';
        }
        pclose(fp);
    }
    if (ip[0] == '\0') snprintf(ip, sizeof(ip), "no-wifi");
    snprintf(g_ip_text, sizeof(g_ip_text), "%s", ip);

    time_t mnow = mono_sec();
    if (g_inet_probe && (g_last_inet_check == 0 || mnow - g_last_inet_check >= 15)) {
        g_last_inet_check = mnow;
        g_inet_ok = probe_tcp("1.1.1.1", 443, 500) || probe_tcp("8.8.8.8", 53, 500);
    }

    tzset();
    time_t wall = time(NULL);
    struct tm tm_now;
    if (localtime_r(&wall, &tm_now)) {
        snprintf(g_time_text, sizeof(g_time_text), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
    }

    int bat = -1;
    FILE *bf = fopen("/sys/class/power_supply/battery/capacity", "r");
    if (bf) { if (fscanf(bf, "%d", &bat) != 1) bat = -1; fclose(bf); }
    g_bat_pct = bat;
    int chg = 0;
    FILE *sf = fopen("/sys/class/power_supply/battery/status", "r");
    if (sf) {
        char st[32] = {0};
        if (fgets(st, sizeof(st), sf) && (strstr(st, "Charging") || strstr(st, "Full"))) chg = 1;
        fclose(sf);
    }
    g_bat_chg = chg;
    if (bat >= 0)
        snprintf(g_bat_text, sizeof(g_bat_text), "%d%%%s", bat, chg ? "+" : "");
    else
        snprintf(g_bat_text, sizeof(g_bat_text), "--%%");
}

static void render_status_bar(void) {
    fill_rect(0, 0, (int)g_width, BAR_H, 0xFF1E242E);
    fill_rect(0, BAR_H, (int)g_width, 2, 0xFF3A4454);

    /* Left of teardrop notch (x=58..430, clear of top-left bezel curve and center notch) */
    int has_wifi_ip = (strcmp(g_ip_text, "no-wifi") != 0);
    uint32_t net_col = g_inet_probe
        ? (g_inet_ok ? 0xFF98C379 : 0xFFE06C75)
        : (has_wifi_ip ? 0xFF61AFEF : 0xFFE06C75);
    const char *net_lbl = g_inet_probe
        ? (g_inet_ok ? "NET" : "OFF")
        : (has_wifi_ip ? "LAN" : "OFF");
    fill_rect(58, 46, 16, 16, net_col);
    draw_str_utf8(84, 38, net_lbl, 2, net_col, 0xFF1E242E, 0);
    draw_str_utf8(148, 38, g_ip_text, 2, 0xFFABB2BF, 0xFF1E242E, 0);

    /* Right of teardrop notch (x=632..1016, clear of center notch and top-right bezel curve) */
    draw_str_utf8(632, 38, g_time_text, 2, 0xFFECEFF4, 0xFF1E242E, 0);

    /* Mini battery icon (x=728..762, y=42..64) + percentage (x=770..850) */
    uint32_t bat_col = (g_bat_pct >= 0 && g_bat_pct < 20) ? 0xFFE06C75 :
                       (g_bat_pct >= 0 && g_bat_pct < 50) ? 0xFFE5C07B : 0xFF98C379;
    draw_rect_border(728, 42, 30, 22, 2, bat_col);
    fill_rect(758, 48, 4, 10, bat_col);
    if (g_bat_pct > 0) {
        int fw = (g_bat_pct * 22) / 100;
        if (fw > 22) fw = 22;
        if (fw < 2) fw = 2;
        fill_rect(732, 46, fw, 14, g_bat_chg ? 0xFF61AFEF : bat_col);
    }
    draw_str_utf8(770, 38, g_bat_text, 2, bat_col, 0xFF1E242E, 0);

    /* Top-right [OFF] screen-sleep button inset 64px from right curve (x=892..1016, y=26..86) */
    fill_rect(892, 26, 124, 60, 0xFF3B242B);
    draw_rect_border(892, 26, 124, 60, 2, 0xFFE06C75);
    draw_str_utf8(930, 40, "OFF", 2, 0xFFE06C75, 0, 0);
}

/* ===== Full 2-Bulsik Korean IME ===== */
static void send_pty_cp(int pty_fd, uint32_t cp) {
    char u8[4];
    size_t n = 0;
    if (cp < 0x80) { u8[0] = (char)cp; n = 1; }
    else if (cp < 0x800) {
        u8[0] = (char)(0xC0 | (cp >> 6));
        u8[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp < 0x10000) {
        u8[0] = (char)(0xE0 | (cp >> 12));
        u8[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        u8[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        u8[0] = (char)(0xF0 | (cp >> 18));
        u8[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        u8[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        u8[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    send_pty(pty_fd, u8, n);
}

static const uint16_t CHO_JAMO[19] = {
    0x3131,0x3132,0x3134,0x3137,0x3138,0x3139,0x3141,0x3142,0x3143,
    0x3145,0x3146,0x3147,0x3148,0x3149,0x314A,0x314B,0x314C,0x314D,0x314E
};
static const int8_t CHO_TO_JONG[19] = {
    1, 2, 4, 7, -1, 8, 16, 17, -1, 19, 20, 21, 22, -1, 23, 24, 25, 26, 27
};
static const int8_t JONG_TO_CHO[28] = {
    -1, 0, 1, -1, 2, -1, -1, 3, 5, -1, -1, -1, -1, -1, -1, -1,
    6, 7, -1, 9, 10, 11, 12, 14, 15, 16, 17, 18
};

static int combine_jung(int j1, int j2) {
    if (j1 == 8 && j2 == 0)  return 9;
    if (j1 == 8 && j2 == 1)  return 10;
    if (j1 == 8 && j2 == 20) return 11;
    if (j1 == 13 && j2 == 4)  return 14;
    if (j1 == 13 && j2 == 5)  return 15;
    if (j1 == 13 && j2 == 20) return 16;
    if (j1 == 18 && j2 == 20) return 19;
    return -1;
}
static int split_jung(int j) {
    switch (j) {
        case 9: case 10: case 11: return 8;
        case 14: case 15: case 16: return 13;
        case 19: return 18;
        default: return -1;
    }
}
static int combine_jong(int j1, int cho2) {
    int j2 = (cho2 >= 0 && cho2 < 19) ? CHO_TO_JONG[cho2] : -1;
    if (j2 < 0) return -1;
    if (j1 == 1 && j2 == 19) return 3;
    if (j1 == 4 && j2 == 22) return 5;
    if (j1 == 4 && j2 == 27) return 6;
    if (j1 == 8 && j2 == 1)  return 9;
    if (j1 == 8 && j2 == 16) return 10;
    if (j1 == 8 && j2 == 17) return 11;
    if (j1 == 8 && j2 == 19) return 12;
    if (j1 == 8 && j2 == 25) return 13;
    if (j1 == 8 && j2 == 26) return 14;
    if (j1 == 8 && j2 == 27) return 15;
    if (j1 == 17 && j2 == 19) return 18;
    return -1;
}
static int split_jong(int j, int *first_jong, int *second_cho) {
    switch (j) {
        case 3:  *first_jong = 1;  *second_cho = 9;  return 1;
        case 5:  *first_jong = 4;  *second_cho = 12; return 1;
        case 6:  *first_jong = 4;  *second_cho = 18; return 1;
        case 9:  *first_jong = 8;  *second_cho = 0;  return 1;
        case 10: *first_jong = 8;  *second_cho = 6;  return 1;
        case 11: *first_jong = 8;  *second_cho = 7;  return 1;
        case 12: *first_jong = 8;  *second_cho = 9;  return 1;
        case 13: *first_jong = 8;  *second_cho = 16; return 1;
        case 14: *first_jong = 8;  *second_cho = 17; return 1;
        case 15: *first_jong = 8;  *second_cho = 18; return 1;
        case 18: *first_jong = 17; *second_cho = 9;  return 1;
        default: return 0;
    }
}

typedef struct { int cho, jung, jong, sent; } kor_ime_t;
static kor_ime_t g_ime = { -1, -1, 0, 0 };

static uint32_t ime_current_cp(void) {
    if (g_ime.cho >= 0 && g_ime.jung >= 0)
        return 0xAC00U + (uint32_t)(g_ime.cho * 21 * 28 + g_ime.jung * 28 + g_ime.jong);
    if (g_ime.cho >= 0) return CHO_JAMO[g_ime.cho];
    if (g_ime.jung >= 0) return 0x314FU + (uint32_t)g_ime.jung;
    return 0;
}
static void ime_emit(int pty_fd, int replace_prev) {
    if (replace_prev && g_ime.sent) send_pty(pty_fd, "\x7f", 1);
    uint32_t cp = ime_current_cp();
    if (cp) { send_pty_cp(pty_fd, cp); g_ime.sent = 1; }
    else { g_ime.sent = 0; }
}
static void ime_commit(void) { g_ime.cho = -1; g_ime.jung = -1; g_ime.jong = 0; g_ime.sent = 0; }

static int ime_backspace(int pty_fd) {
    if (!g_ime.sent) return 0;
    if (g_ime.jong > 0) {
        int f = 0, s = 0;
        if (split_jong(g_ime.jong, &f, &s)) g_ime.jong = f;
        else g_ime.jong = 0;
        ime_emit(pty_fd, 1);
        return 1;
    }
    if (g_ime.jung >= 0) {
        int base = split_jung(g_ime.jung);
        if (base >= 0) { g_ime.jung = base; ime_emit(pty_fd, 1); return 1; }
        g_ime.jung = -1;
        if (g_ime.cho >= 0) { ime_emit(pty_fd, 1); return 1; }
    }
    send_pty(pty_fd, "\x7f", 1);
    ime_commit();
    return 1;
}

static int map_2bulsik(char ch, int *is_v, int *idx) {
    switch (ch) {
        case 'r': *is_v = 0; *idx = 0;  return 1;
        case 'R': *is_v = 0; *idx = 1;  return 1;
        case 's': case 'S': *is_v = 0; *idx = 2;  return 1;
        case 'e': *is_v = 0; *idx = 3;  return 1;
        case 'E': *is_v = 0; *idx = 4;  return 1;
        case 'f': case 'F': *is_v = 0; *idx = 5;  return 1;
        case 'a': case 'A': *is_v = 0; *idx = 6;  return 1;
        case 'q': *is_v = 0; *idx = 7;  return 1;
        case 'Q': *is_v = 0; *idx = 8;  return 1;
        case 't': *is_v = 0; *idx = 9;  return 1;
        case 'T': *is_v = 0; *idx = 10; return 1;
        case 'd': case 'D': *is_v = 0; *idx = 11; return 1;
        case 'w': *is_v = 0; *idx = 12; return 1;
        case 'W': *is_v = 0; *idx = 13; return 1;
        case 'c': case 'C': *is_v = 0; *idx = 14; return 1;
        case 'z': case 'Z': *is_v = 0; *idx = 15; return 1;
        case 'x': case 'X': *is_v = 0; *idx = 16; return 1;
        case 'v': case 'V': *is_v = 0; *idx = 17; return 1;
        case 'g': case 'G': *is_v = 0; *idx = 18; return 1;
        case 'k': case 'K': *is_v = 1; *idx = 0;  return 1;
        case 'o': *is_v = 1; *idx = 1;  return 1;
        case 'i': case 'I': *is_v = 1; *idx = 2;  return 1;
        case 'O': *is_v = 1; *idx = 3;  return 1;
        case 'j': case 'J': *is_v = 1; *idx = 4;  return 1;
        case 'p': *is_v = 1; *idx = 5;  return 1;
        case 'u': case 'U': *is_v = 1; *idx = 6;  return 1;
        case 'P': *is_v = 1; *idx = 7;  return 1;
        case 'h': case 'H': *is_v = 1; *idx = 8;  return 1;
        case 'y': case 'Y': *is_v = 1; *idx = 12; return 1;
        case 'n': case 'N': *is_v = 1; *idx = 13; return 1;
        case 'b': case 'B': *is_v = 1; *idx = 17; return 1;
        case 'm': case 'M': *is_v = 1; *idx = 18; return 1;
        case 'l': case 'L': *is_v = 1; *idx = 20; return 1;
        default: return 0;
    }
}

static void ime_feed_char(int pty_fd, char ch) {
    int is_v = 0, idx = 0;
    if (!map_2bulsik(ch, &is_v, &idx)) {
        ime_commit();
        send_pty(pty_fd, &ch, 1);
        return;
    }
    if (!is_v) {
        if (g_ime.cho >= 0 && g_ime.jung >= 0) {
            if (g_ime.jong == 0) {
                int jg = CHO_TO_JONG[idx];
                if (jg > 0) { g_ime.jong = jg; ime_emit(pty_fd, 1); return; }
            } else {
                int cj = combine_jong(g_ime.jong, idx);
                if (cj > 0) { g_ime.jong = cj; ime_emit(pty_fd, 1); return; }
            }
        }
        ime_commit();
        g_ime.cho = idx;
        ime_emit(pty_fd, 0);
    } else {
        if (g_ime.cho >= 0 && g_ime.jung < 0) {
            g_ime.jung = idx;
            ime_emit(pty_fd, 1);
            return;
        }
        if (g_ime.cho >= 0 && g_ime.jung >= 0 && g_ime.jong == 0) {
            int cj = combine_jung(g_ime.jung, idx);
            if (cj >= 0) { g_ime.jung = cj; ime_emit(pty_fd, 1); return; }
            ime_commit();
            g_ime.jung = idx;
            ime_emit(pty_fd, 0);
            return;
        }
        if (g_ime.cho >= 0 && g_ime.jung >= 0 && g_ime.jong > 0) {
            int f = 0, next_cho = -1;
            if (split_jong(g_ime.jong, &f, &next_cho)) {
                g_ime.jong = f;
                ime_emit(pty_fd, 1);
            } else {
                next_cho = JONG_TO_CHO[g_ime.jong];
                g_ime.jong = 0;
                ime_emit(pty_fd, 1);
            }
            ime_commit();
            g_ime.cho = next_cho;
            g_ime.jung = idx;
            ime_emit(pty_fd, 0);
            return;
        }
        if (g_ime.cho < 0 && g_ime.jung >= 0) {
            int cj = combine_jung(g_ime.jung, idx);
            if (cj >= 0) { g_ime.jung = cj; ime_emit(pty_fd, 1); return; }
        }
        ime_commit();
        g_ime.jung = idx;
        ime_emit(pty_fd, 0);
    }
}

/* ===== Touch On-Screen Keyboard (y = 1552..2366, Korean 2-Bulsik + English + Symbols) ===== */
enum {
    K_CHAR = 0, K_SHIFT, K_SYM, K_KOR, K_CTRL, K_BS, K_ENTER, K_ESC, K_TAB,
    K_UP, K_DOWN, K_LEFT, K_RIGHT
};

typedef struct {
    int x, y, w, h;
    int kind;
    const char *label;
    const char *sym_label;
    const char *kor_label;
    const char *kor_shift_label;
    char ch, shift_ch, sym_ch;
} vkey_t;

static vkey_t g_keys[64];
static int g_num_keys = 0;
static int g_shift = 0, g_sym = 0, g_kor = 0, g_ctrl = 0;
static int g_pressed_key = -1;
static int g_kbd_dirty = 1;

static void add_key(int x, int y, int w, int h, int kind,
                    const char *label, const char *sym_label,
                    const char *kor_label, const char *kor_shift_label,
                    char ch, char shift_ch, char sym_ch) {
    if (g_num_keys >= 64) return;
    vkey_t *k = &g_keys[g_num_keys++];
    k->x = x; k->y = y; k->w = w; k->h = h;
    k->kind = kind;
    k->label = label;
    k->sym_label = sym_label ? sym_label : label;
    k->kor_label = kor_label ? kor_label : label;
    k->kor_shift_label = kor_shift_label ? kor_shift_label : k->kor_label;
    k->ch = ch; k->shift_ch = shift_ch; k->sym_ch = sym_ch;
}

static void init_keyboard(void) {
    g_num_keys = 0;
    int pad = 8;

    const char *r0_lbl[9] = {"ESC", "TAB", "CTL", "/", "-", "UP", "DN", "LT", "RT"};
    int r0_knd[9] = {K_ESC, K_TAB, K_CTRL, K_CHAR, K_CHAR, K_UP, K_DOWN, K_LEFT, K_RIGHT};
    char r0_ch[9] = {0, 0, 0, '/', '-', 0, 0, 0, 0};
    char r0_sy[9] = {0, 0, 0, '\\', '_', 0, 0, 0, 0};
    int w0 = (1080 - pad * 10) / 9;
    for (int i = 0; i < 9; i++) {
        const char *sl = (i == 3) ? "\\" : (i == 4 ? "_" : r0_lbl[i]);
        add_key(pad + i * (w0 + pad), 1560, w0, 110, r0_knd[i], r0_lbl[i], sl, r0_lbl[i], sl, r0_ch[i], r0_sy[i], r0_sy[i]);
    }

    const char *r1 = "qwertyuiop";
    const char *r1s = "1234567890";
    static const char *r1k[10]  = {"ㅂ","ㅈ","ㄷ","ㄱ","ㅅ","ㅛ","ㅕ","ㅑ","ㅐ","ㅔ"};
    static const char *r1ks[10] = {"ㅃ","ㅉ","ㄸ","ㄲ","ㅆ","ㅛ","ㅕ","ㅑ","ㅒ","ㅖ"};
    static char r1l[10][2], r1sl[10][2];
    int w1 = (1080 - pad * 11) / 10;
    for (int i = 0; i < 10; i++) {
        r1l[i][0] = r1[i]; r1l[i][1] = 0;
        r1sl[i][0] = r1s[i]; r1sl[i][1] = 0;
        add_key(pad + i * (w1 + pad), 1684, w1, 156, K_CHAR, r1l[i], r1sl[i], r1k[i], r1ks[i],
                r1[i], (char)(r1[i] - 32), r1s[i]);
    }

    const char *r2 = "asdfghjkl";
    const char *r2s = "!@#$%^&*(";
    static const char *r2k[9] = {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"};
    static char r2l[9][2], r2sl[9][2];
    int w2 = (1080 - pad * 10) / 9;
    for (int i = 0; i < 9; i++) {
        r2l[i][0] = r2[i]; r2l[i][1] = 0;
        r2sl[i][0] = r2s[i]; r2sl[i][1] = 0;
        add_key(pad + i * (w2 + pad), 1854, w2, 156, K_CHAR, r2l[i], r2sl[i], r2k[i], r2k[i],
                r2[i], (char)(r2[i] - 32), r2s[i]);
    }

    const char *r3 = "zxcvbnm";
    const char *r3s = ")_+=[];";
    static const char *r3k[7] = {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"};
    static char r3l[7][2], r3sl[7][2];
    int sw = 136, bw = 148;
    int w3 = (1080 - sw - bw - pad * 10) / 7;
    int x = pad;
    add_key(x, 2024, sw, 156, K_SHIFT, "SHF", "SHF", "SHF", "SHF", 0, 0, 0);
    x += sw + pad;
    for (int i = 0; i < 7; i++) {
        r3l[i][0] = r3[i]; r3l[i][1] = 0;
        r3sl[i][0] = r3s[i]; r3sl[i][1] = 0;
        add_key(x, 2024, w3, 156, K_CHAR, r3l[i], r3sl[i], r3k[i], r3k[i],
                r3[i], (char)(r3[i] - 32), r3s[i]);
        x += w3 + pad;
    }
    add_key(x, 2024, 1080 - x - pad, 156, K_BS, "BS", "BS", "BS", "BS", 0, 0, 0);

    add_key(8,   2194, 118, 172, K_SYM,   "123", "ABC", "123", "123", 0, 0, 0);
    add_key(134, 2194, 118, 172, K_KOR,   "한/영", "한/영", "한글", "한글", 0, 0, 0);
    add_key(260, 2194,  76, 172, K_CHAR,  ",",   "'",   ",",   "<",   ',', '<', '\'');
    add_key(344, 2194, 348, 172, K_CHAR,  "SPACE", "SPACE", "간격", "간격", ' ', ' ', ' ');
    add_key(700, 2194,  76, 172, K_CHAR,  ".",   "\"",  ".",   ">",   '.', '>', '"');
    add_key(784, 2194,  76, 172, K_CHAR,  ":",   "|",   ":",   "~",   ':', '~', '|');
    add_key(868, 2194, 204, 172, K_ENTER, "ENTER", "ENTER", "ENTER", "ENTER", 0, 0, 0);
}

static void render_keyboard(void) {
    fill_rect(0, 1548, (int)g_width, (int)g_height - 1548, 0xFF141820);
    fill_rect(0, 1548, (int)g_width, 3, 0xFF3A4454);
    for (int i = 0; i < g_num_keys; i++) {
        vkey_t *k = &g_keys[i];
        int active = (i == g_pressed_key) ||
                     (k->kind == K_SHIFT && g_shift) ||
                     (k->kind == K_SYM && g_sym) ||
                     (k->kind == K_KOR && g_kor) ||
                     (k->kind == K_CTRL && g_ctrl);
        uint32_t bg = 0xFF252C38, bd = 0xFF3F4A5E, fg = 0xFFECEFF4;
        if (k->kind == K_ENTER) { bg = 0xFF1F4A38; bd = 0xFF98C379; fg = 0xFF98C379; }
        else if (k->kind == K_BS) { bg = 0xFF3D252C; bd = 0xFFE06C75; fg = 0xFFE06C75; }
        else if (k->kind == K_KOR && g_kor) { bg = 0xFF1E4C6E; bd = 0xFF61AFEF; fg = 0xFFFFFFFF; }
        else if (k->kind != K_CHAR) { bg = 0xFF1D2430; }
        if (active && !(k->kind == K_KOR && g_kor)) { bg = 0xFF4C78A8; bd = 0xFFFFFFFF; fg = 0xFFFFFFFF; }

        fill_rect(k->x, k->y, k->w, k->h, bg);
        draw_rect_border(k->x, k->y, k->w, k->h, 2, bd);

        char tmp[16];
        const char *lbl;
        if (g_sym) lbl = k->sym_label;
        else if (g_kor) lbl = g_shift ? k->kor_shift_label : k->kor_label;
        else {
            lbl = k->label;
            if (g_shift && k->kind == K_CHAR && k->shift_ch && strlen(lbl) == 1) {
                tmp[0] = k->shift_ch; tmp[1] = '\0'; lbl = tmp;
            }
        }
        int dcols = utf8_display_cols(lbl);
        int sc = (dcols <= 2 && k->kind == K_CHAR && k->ch != ' ') ? 3 : 2;
        int tw = dcols * 8 * sc;
        int th = 16 * sc;
        draw_str_utf8(k->x + (k->w - tw) / 2, k->y + (k->h - th) / 2, lbl, sc, fg, bg, 0);
    }
    g_kbd_dirty = 0;
}

static void handle_touch_tap(int tx, int ty, int pty_fd) {
    if (ty < BAR_H + 4 && tx >= 875) {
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
                case K_SYM:   ime_commit(); g_sym = !g_sym; g_shift = 0; break;
                case K_KOR:   ime_commit(); g_kor = !g_kor; g_sym = 0; g_shift = 0; break;
                case K_CTRL:  ime_commit(); g_ctrl = !g_ctrl; break;
                case K_BS:
                    if (!ime_backspace(pty_fd)) send_pty(pty_fd, "\x7f", 1);
                    break;
                case K_ENTER: ime_commit(); send_pty(pty_fd, "\r", 1); break;
                case K_ESC:   ime_commit(); send_pty(pty_fd, "\x1b", 1); break;
                case K_TAB:   ime_commit(); send_pty(pty_fd, "\t", 1); break;
                case K_UP:    ime_commit(); send_pty(pty_fd, "\x1b[A", 3); break;
                case K_DOWN:  ime_commit(); send_pty(pty_fd, "\x1b[B", 3); break;
                case K_RIGHT: ime_commit(); send_pty(pty_fd, "\x1b[C", 3); break;
                case K_LEFT:  ime_commit(); send_pty(pty_fd, "\x1b[D", 3); break;
                case K_CHAR: {
                    char c = g_sym ? k->sym_ch : (g_shift ? k->shift_ch : k->ch);
                    if (g_ctrl) {
                        ime_commit();
                        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
                        else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);
                        g_ctrl = 0;
                        send_pty(pty_fd, &c, 1);
                    } else if (g_kor && !g_sym && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
                        ime_feed_char(pty_fd, c);
                    } else {
                        ime_commit();
                        send_pty(pty_fd, &c, 1);
                    }
                    if (g_shift) g_shift = 0;
                    break;
                }
            }
            return;
        }
    }
}

static int g_hw_shift = 0, g_hw_ctrl = 0;
static void handle_hw_key(uint16_t code, int32_t value, int pty_fd) {
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) { g_hw_shift = (value != 0); return; }
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL) { g_hw_ctrl = (value != 0); return; }
    if (value == 0) return;

    if (code == KEY_POWER) {
        drm_set_power(!g_screen_on);
        if (g_screen_on) { g_term_dirty = 1; g_kbd_dirty = 1; }
        return;
    }
    if (code == KEY_VOLUMEUP && g_screen_on) { g_brightness += 40; if (g_brightness > 306) g_brightness = 306; set_backlight(g_brightness); return; }
    if (code == KEY_VOLUMEDOWN && g_screen_on) { g_brightness -= 40; if (g_brightness < 20) g_brightness = 20; set_backlight(g_brightness); return; }
    if (!g_screen_on) return;

    if (code == KEY_RIGHTALT || code == KEY_HANGEUL || (code == KEY_SPACE && g_hw_shift)) {
        ime_commit();
        g_kor = !g_kor;
        g_sym = 0;
        g_kbd_dirty = 1;
        return;
    }

    switch (code) {
        case KEY_ENTER: case KEY_KPENTER: ime_commit(); send_pty(pty_fd, "\r", 1); return;
        case KEY_BACKSPACE: if (!ime_backspace(pty_fd)) send_pty(pty_fd, "\x7f", 1); return;
        case KEY_TAB:   ime_commit(); send_pty(pty_fd, "\t", 1); return;
        case KEY_ESC:   ime_commit(); send_pty(pty_fd, "\x1b", 1); return;
        case KEY_UP:    ime_commit(); send_pty(pty_fd, "\x1b[A", 3); return;
        case KEY_DOWN:  ime_commit(); send_pty(pty_fd, "\x1b[B", 3); return;
        case KEY_RIGHT: ime_commit(); send_pty(pty_fd, "\x1b[C", 3); return;
        case KEY_LEFT:  ime_commit(); send_pty(pty_fd, "\x1b[D", 3); return;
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
            if (g_hw_ctrl) {
                ime_commit();
                if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
                else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);
                send_pty(pty_fd, &c, 1);
            } else if (g_kor && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
                ime_feed_char(pty_fd, c);
            } else {
                ime_commit();
                send_pty(pty_fd, &c, 1);
            }
        }
    }
}

static int validate_autologin_user(const char *u) {
    if (!u || !u[0]) return 0;
    size_t len = strlen(u);
    if (len > 32) return 0;
    if (strcmp(u, "root") == 0) return 0;
    if (u[0] == '-') return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)u[i];
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.')) return 0;
    }
    struct passwd *pw = getpwnam(u);
    if (!pw || pw->pw_uid == 0) return 0;
    return 1;
}

static int spawn_shell(pid_t *out_pid) {
    struct winsize ws = { .ws_row = TERM_ROWS, .ws_col = TERM_COLS, .ws_xpixel = 0, .ws_ypixel = 0 };
    struct termios tio;
    memset(&tio, 0, sizeof(tio));
    tio.c_iflag = ICRNL | IXON | IUTF8;
    tio.c_oflag = OPOST | ONLCR;
    tio.c_cflag = CS8 | CREAD | CLOCAL;
    tio.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;
    tio.c_cc[VINTR] = 3;
    tio.c_cc[VQUIT] = 28;
    tio.c_cc[VERASE] = 127;
    tio.c_cc[VKILL] = 21;
    tio.c_cc[VEOF] = 4;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VSUSP] = 26;
    tio.c_cc[VWERASE] = 23;

    int master = -1;
    pid_t pid = forkpty(&master, NULL, &tio, &ws);
    if (pid < 0) return -1;
    if (pid == 0) {
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("LANG", "C.UTF-8", 1);
        setenv("LC_ALL", "C.UTF-8", 1);
        setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
        if (g_autologin_user[0] != '\0' && validate_autologin_user(g_autologin_user)) {
            struct passwd *pw = getpwnam(g_autologin_user);
            if (pw && pw->pw_uid != 0) {
                const char *home = (pw->pw_dir && pw->pw_dir[0]) ? pw->pw_dir : "/";
                setenv("HOME", home, 1);
                if (chdir(home) != 0) { if (chdir("/") != 0) {} }
                execl("/bin/su", "su", "-", g_autologin_user, (char *)NULL);
                _exit(127);
            }
        }
        if (chdir("/") != 0) {}
        /* Default: require authenticated /bin/login (never fall back to a root shell) */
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

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [OPTIONS]\n"
        "  --autologin <user>           Opt-in console auto-login for a non-root user\n"
        "                               (default: spawn /bin/login)\n"
        "  --no-inet-probe              Disable periodic 1.1.1.1:443 / 8.8.8.8:53 probe\n"
        "  --font <path>                Path to GNU Unifont BMP bitmap table\n"
        "                               (default: %s)\n"
        "  --render-ppm <in> <out.ppm>  Offline PTY-to-PPM renderer for visual QA\n"
        "  -h, --help                   Show this help message\n",
        prog, UNIFONT_PATH);
}

int main(int argc, char **argv) {
    const char *render_in = NULL;
    const char *render_out = NULL;
    const char *autologin_arg = NULL;

    const char *env_al = getenv("M23XQ_AUTOLOGIN_USER");
    if (env_al && env_al[0]) autologin_arg = env_al;
    const char *env_probe = getenv("M23XQ_INET_PROBE");
    if (env_probe && strcmp(env_probe, "0") == 0) g_inet_probe = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--autologin") == 0 && i + 1 < argc) {
            autologin_arg = argv[++i];
        } else if (strcmp(argv[i], "--no-inet-probe") == 0) {
            g_inet_probe = 0;
        } else if (strcmp(argv[i], "--font") == 0 && i + 1 < argc) {
            g_font_path = argv[++i];
        } else if (strcmp(argv[i], "--render-ppm") == 0 && i + 2 < argc) {
            render_in = argv[++i];
            render_out = argv[++i];
        } else {
            fprintf(stderr, "Unknown or incomplete option: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (render_in && render_out) {
        unifont_init();
        g_width = 1080; g_height = 2408; g_pitch = g_width * 4;
        g_fb_size = (uint64_t)g_pitch * g_height;
        g_fb = calloc(1, g_fb_size);
        if (!g_fb) return 1;
        term_clear_all();
        init_keyboard();
        update_status_text();
        FILE *rf = fopen(render_in, "rb");
        if (!rf) { perror(render_in); free(g_fb); return 2; }
        char rbuf[4096];
        size_t rn;
        while ((rn = fread(rbuf, 1, sizeof(rbuf), rf)) > 0) term_feed(rbuf, rn);
        fclose(rf);
        render_status_bar();
        render_terminal();
        render_keyboard();
        int pfd = open(render_out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (pfd < 0) { perror(render_out); free(g_fb); return 3; }
        FILE *pf = fdopen(pfd, "wb");
        if (!pf) { close(pfd); free(g_fb); return 3; }
        fprintf(pf, "P6\n%u %u\n255\n", g_width, g_height);
        for (uint32_t y = 0; y < g_height; y++) {
            uint8_t row[1080 * 3];
            for (uint32_t x = 0; x < g_width; x++) {
                uint32_t px = g_fb[(size_t)y * g_width + x];
                row[x * 3 + 0] = (uint8_t)((px >> 16) & 0xFF);
                row[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFF);
                row[x * 3 + 2] = (uint8_t)(px & 0xFF);
            }
            fwrite(row, 1, sizeof(row), pf);
        }
        fclose(pf);
        free(g_fb);
        return 0;
    }

    if (autologin_arg && autologin_arg[0]) {
        if (!validate_autologin_user(autologin_arg)) {
            fprintf(stderr, "ERROR: Invalid --autologin user '%s' (must be an existing non-root user)\n", autologin_arg);
            return 2;
        }
        snprintf(g_autologin_user, sizeof(g_autologin_user), "%s", autologin_arg);
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    unifont_init();
    if (drm_init() != 0) return 1;
    term_clear_all();
    init_keyboard();
    update_status_text();
    render_status_bar();
    render_terminal();
    render_keyboard();
    drm_flush();

    pid_t sh_pid = -1;
    g_pty_fd = spawn_shell(&sh_pid);
    if (g_pty_fd < 0) {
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
        int idx_pty = nfds; pfds[nfds++] = (struct pollfd){ .fd = g_pty_fd, .events = POLLIN };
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

        if (pr == 0 && g_pressed_key >= 0) {
            g_pressed_key = -1;
            g_kbd_dirty = 1;
        }

        if (pfds[idx_pty].revents & (POLLIN | POLLHUP)) {
            char buf[8192];
            ssize_t n = read(g_pty_fd, buf, sizeof(buf));
            if (n > 0) {
                term_feed(buf, (size_t)n);
            } else if (n == 0 || (n < 0 && errno != EAGAIN)) {
                close(g_pty_fd);
                ime_commit();
                pid_t reaped;
                while ((reaped = waitpid(-1, NULL, WNOHANG)) > 0) {
                    if (reaped == sh_pid) sh_pid = -1;
                }
                if (g_quit) { g_pty_fd = -1; break; }
                usleep(200000);
                term_clear_all();
                g_pty_fd = spawn_shell(&sh_pid);
                if (g_pty_fd < 0) break;
            }
        }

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
                        handle_touch_tap(cur_tx, cur_ty, g_pty_fd);
                    }
                }
            }
        }

        if (idx_pwr >= 0 && (pfds[idx_pwr].revents & POLLIN)) {
            struct input_event ev;
            while (read(pwr_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY) handle_hw_key(ev.code, ev.value, g_pty_fd);
            }
        }
        if (idx_vol >= 0 && (pfds[idx_vol].revents & POLLIN)) {
            struct input_event ev;
            while (read(vol_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY) handle_hw_key(ev.code, ev.value, g_pty_fd);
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
                    if (ev.type == EV_KEY) handle_hw_key(ev.code, ev.value, g_pty_fd);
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

        pid_t reaped;
        while ((reaped = waitpid(-1, NULL, WNOHANG)) > 0) {
            if (reaped == sh_pid) sh_pid = -1;
        }
        time_t now = mono_sec();
        if (now - last_kbd_scan >= 3) {
            last_kbd_scan = now;
            if (n_kbds < 4) n_kbds = open_hw_keyboards(kbd_fds, kbd_paths, n_kbds, 4);
        }
        int status_dirty = 0;
        if (g_screen_on && now - last_status >= 5) {
            last_status = now;
            update_status_text();
            status_dirty = 1;
        }

        if (g_screen_on && !g_sync_update && (g_term_dirty || g_kbd_dirty || status_dirty)) {
            if (status_dirty) render_status_bar();
            if (g_term_dirty) render_terminal();
            if (g_kbd_dirty)  render_keyboard();
            drm_flush();
        }
    }

    drm_set_power(0);
    if (g_pty_fd >= 0) close(g_pty_fd);
    if (sh_pid > 0) kill(sh_pid, SIGHUP);
    if (g_fb) munmap(g_fb, g_fb_size);
    if (g_uni_map != MAP_FAILED) munmap(g_uni_map, UNIFONT_SIZE);
    if (g_drm_fd >= 0) close(g_drm_fd);
    return 0;
}
