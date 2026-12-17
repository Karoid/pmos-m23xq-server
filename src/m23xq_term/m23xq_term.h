/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * m23xq_term.h - Shared interfaces for modular native DRM/KMS UTF-8 Terminal
 *                + Korean 2-Bulsik IME + Notch-Safe Status Bar (m23xq)
 */
#ifndef M23XQ_TERM_H
#define M23XQ_TERM_H

#include <drm.h>
#include <drm_mode.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* ===== GNU Unifont BMP Flat Table Format ===== */
#define UNIFONT_DEFAULT_PATH "/usr/share/m23xq-term/unifont_bmp.bin"
#define M23U_MAGIC           "M23U"
#define M23U_VERSION         1U
#define M23U_HEADER_SIZE     8U
#define M23U_FILE_SIZE       (M23U_HEADER_SIZE + 65536U + 65536U * 32U)

/* ===== Terminal Grid Hard Caps ===== */
#define TERM_MAX_COLS        160
#define TERM_MAX_ROWS        80
#define TERM_SYNC_TIMEOUT_MS 200

/* ===== Color Palette ===== */
#define COL_DEF_BG           0xFF10141AU
#define COL_DEF_FG           0xFFECEFF4U
#define COL_BAR_BG           0xFF1E242EU
#define COL_BAR_DIV          0xFF3A4454U
#define COL_CURSOR_BG        0xFF98C379U
#define COL_ACCENT_GREEN     0xFF98C379U
#define COL_ACCENT_RED       0xFFE06C75U
#define COL_ACCENT_YELLOW    0xFFE5C07BU
#define COL_ACCENT_BLUE      0xFF61AFEFU
#define COL_MUTED_TEXT       0xFFABB2BFU

/* ===== Panel Layout Derived from (fb_width, fb_height) ===== */
typedef struct {
    int fb_w;
    int fb_h;
    int bar_h;
    int bar_left_x;
    int bar_right_margin;
    int bar_text_y;
    int bar_scale;
    int off_x;
    int off_y;
    int off_w;
    int off_h;
    int term_x0;
    int term_y0;
    int term_scale;
    int cell_w;
    int cell_h;
    int term_cols;
    int term_rows;
    int kbd_y0;
    int kbd_bottom_pad;
} layout_t;

/* ===== DRM/KMS Dumb Framebuffer + Unifont State ===== */
typedef struct {
    int drm_fd;
    uint32_t conn_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t handle;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint64_t fb_size;
    uint32_t *fb;       /* Live DRM scanout buffer (mmap) */
    uint32_t *back;     /* RAM shadow backbuffer (all drawing targets here) */
    struct drm_mode_modeinfo mode;
    int screen_on;
    int brightness;
    int fb_owned_malloc;
    void *uni_map;
    const uint8_t *uni_widths;
    const uint8_t *uni_glyphs;
} fb_state_t;

/* ===== Terminal Emulator State ===== */
typedef struct {
    uint32_t cp;
    uint32_t fg;
    uint32_t bg;
    uint8_t width; /* 1=normal, 2=wide lead, 0=wide trail */
} vt_cell_t;

typedef struct {
    int cols;
    int rows;
    vt_cell_t cells[TERM_MAX_ROWS][TERM_MAX_COLS];
    vt_cell_t alt_cells[TERM_MAX_ROWS][TERM_MAX_COLS];
    int in_alt;
    int app_cursor; /* DECCKM (?1h/l): arrows/Home/End send ESC O x */
    int cx, cy;
    int saved_cx, saved_cy;
    int alt_saved_cx, alt_saved_cy;
    int scroll_top, scroll_bot;
    int wrap_pending;
    int cursor_visible;
    int sync_update;
    int64_t sync_start_ms;
    int64_t last_render_ms;
    uint32_t cur_fg, cur_bg;
    int cur_bold, cur_dim, cur_rev;
    int esc_state; /* 0=normal, 1=ESC, 2=CSI, 3=OSC, 4=charset, 5=OSC_ESC, 6=STR, 7=STR_ESC */
    char csi_buf[128];
    int csi_len;
    char osc_buf[128];
    int osc_len;
    uint32_t u8_cp;
    uint32_t u8_min_cp;
    int u8_rem;
    int dirty;
} vt_state_t;

/* ===== Status Bar + Async Non-Blocking Reachability State ===== */
typedef struct {
    char ip_text[32];
    char time_text[16];
    char bat_text[24];
    int inet_probe_enabled;
    int inet_ok;
    int bat_pct;
    int bat_chg;
    int probe_fd;
    int probe_step; /* 0=idle, 1=target1, 2=target2 */
    int64_t probe_start_ms;
    int64_t last_inet_check_ms;
    int64_t last_status_ms;
    int dirty;
} status_state_t;

/* ===== Touch Keyboard + Korean 2-Bulsik IME + Hardware Input ===== */
enum {
    K_CHAR = 0, K_SHIFT, K_SYM, K_KOR, K_CTRL, K_BS, K_ENTER, K_ESC, K_TAB,
    K_UP, K_DOWN, K_LEFT, K_RIGHT
};

typedef struct {
    int x, y, w, h;
    int kind;
    const char *label;
    const char *sym_label;
    const char *sym_shift_label;
    const char *kor_label;
    const char *kor_shift_label;
    char ch, shift_ch, sym_ch, sym_shift_ch;
} vkey_t;

typedef struct {
    int cho;
    int jung;
    int jong;
    int sent;
} kor_ime_t;

#define MAX_HW_KBDS 4

typedef struct {
    vkey_t keys[64];
    int num_keys;
    int shift, sym, kor, ctrl;
    int pressed_key;
    int prev_pressed_key;
    int prev_layer_mask;
    int full_redraw;
    int hw_shift, hw_ctrl;
    kor_ime_t ime;
    int dirty;
    int ts_fd;
    int pwr_fd;
    int vol_fd;
    int kbd_fds[MAX_HW_KBDS];
    char kbd_paths[MAX_HW_KBDS][300];
    int n_kbds;
} kbd_state_t;

/* ===== Common Time & PTY Helpers (main.c / drm_fb.c) ===== */
int64_t mono_ms(void);
void send_pty(int pty_fd, const char *s, size_t n);

/* ===== drm_fb.c ===== */
void layout_compute(layout_t *l, int fb_w, int fb_h);
int drm_init(fb_state_t *fb);
int drm_set_power(fb_state_t *fb, int on);
void drm_flush_band(fb_state_t *fb, int y0, int y1);
void drm_flush(fb_state_t *fb);
void drm_cleanup(fb_state_t *fb);
void set_backlight(int level);
void unifont_init(fb_state_t *fb, const char *path);
void unifont_cleanup(fb_state_t *fb);
int cp_cell_width(uint32_t cp);
int is_wide_cp(uint32_t cp);
uint32_t utf8_decode_one(const unsigned char **pp);
int utf8_display_cols(const char *s);
void fill_rect(fb_state_t *fb, int x, int y, int w, int h, uint32_t col);
void draw_rect_border(fb_state_t *fb, int x, int y, int w, int h, int t, uint32_t col);
uint32_t blend_dim(uint32_t fg, uint32_t bg);
void draw_glyph(fb_state_t *fb, int x, int y, uint32_t cp, int scale,
                uint32_t fg, uint32_t bg, int opaque, int target_cols);
void draw_str_utf8(fb_state_t *fb, int x, int y, const char *s, int scale,
                   uint32_t fg, uint32_t bg, int opaque);

/* ===== vt_emu.c ===== */
void vt_init(vt_state_t *vt, int cols, int rows);
void vt_reset(vt_state_t *vt);
void vt_feed(vt_state_t *vt, int pty_fd, const char *buf, size_t n, int64_t now_ms);
int vt_check_sync_timeout(vt_state_t *vt, int64_t now_ms);
void vt_render(fb_state_t *fb, const layout_t *l, vt_state_t *vt);

/* ===== status_bar.c ===== */
void status_init(status_state_t *st, int inet_probe_enabled);
void status_cleanup(status_state_t *st);
void status_refresh_local(status_state_t *st);
void status_tick(status_state_t *st, int64_t now_ms);
void status_probe_on_writable(status_state_t *st, int64_t now_ms);
void status_render(fb_state_t *fb, const layout_t *l, const status_state_t *st);

/* ===== ime_kbd.c ===== */
void ime_commit(kbd_state_t *kbd);
void kbd_init_layout(kbd_state_t *kbd, const layout_t *l);
void kbd_render(fb_state_t *fb, const layout_t *l, kbd_state_t *kbd, int *dirty_y0, int *dirty_y1);
void kbd_open_inputs(kbd_state_t *kbd);
void kbd_rescan_hw_keyboards(kbd_state_t *kbd);
void kbd_drop_hw_keyboard(kbd_state_t *kbd, int idx);
void kbd_close_inputs(kbd_state_t *kbd);
void kbd_handle_touch_tap(kbd_state_t *kbd, fb_state_t *fb, const layout_t *l,
                          int tx, int ty, int pty_fd, int app_cursor);
void kbd_handle_hw_key(kbd_state_t *kbd, fb_state_t *fb, uint16_t code,
                       int32_t val, int pty_fd, int app_cursor);

#endif /* M23XQ_TERM_H */
