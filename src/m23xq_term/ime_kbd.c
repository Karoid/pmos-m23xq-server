/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * ime_kbd.c - Korean 2-Bulsik IME, layout-derived multi-layer touch keyboard,
 *             and USB/Bluetooth evdev hardware keyboard manager (with EVIOCGRAB).
 */
#define _GNU_SOURCE
#include "m23xq_term.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ===== Full 2-Bulsik Korean IME ===== */
static void send_pty_cp(int pty_fd, uint32_t cp) {
    char u8[4];
    size_t n = 0;
    if (cp < 0x80) {
        u8[0] = (char)cp; n = 1;
    } else if (cp < 0x800) {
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
    if (j == 9 || j == 10 || j == 11) return 8;
    if (j == 14 || j == 15 || j == 16) return 13;
    if (j == 19) return 18;
    return -1;
}

static int combine_jong(int jg, int cho_idx) {
    if (jg == 1 && cho_idx == 9)  return 3;
    if (jg == 4 && cho_idx == 12) return 5;
    if (jg == 4 && cho_idx == 18) return 6;
    if (jg == 8 && cho_idx == 0)  return 9;
    if (jg == 8 && cho_idx == 6)  return 10;
    if (jg == 8 && cho_idx == 7)  return 11;
    if (jg == 8 && cho_idx == 9)  return 12;
    if (jg == 8 && cho_idx == 16) return 13;
    if (jg == 8 && cho_idx == 17) return 14;
    if (jg == 8 && cho_idx == 18) return 15;
    if (jg == 17 && cho_idx == 9) return 18;
    return -1;
}

static int split_jong(int jg, int *first_jg, int *second_cho) {
    switch (jg) {
        case 3:  *first_jg = 1;  *second_cho = 9;  return 1;
        case 5:  *first_jg = 4;  *second_cho = 12; return 1;
        case 6:  *first_jg = 4;  *second_cho = 18; return 1;
        case 9:  *first_jg = 8;  *second_cho = 0;  return 1;
        case 10: *first_jg = 8;  *second_cho = 6;  return 1;
        case 11: *first_jg = 8;  *second_cho = 7;  return 1;
        case 12: *first_jg = 8;  *second_cho = 9;  return 1;
        case 13: *first_jg = 8;  *second_cho = 16; return 1;
        case 14: *first_jg = 8;  *second_cho = 17; return 1;
        case 15: *first_jg = 8;  *second_cho = 18; return 1;
        case 18: *first_jg = 17; *second_cho = 9;  return 1;
        default: return 0;
    }
}

static uint32_t ime_current_cp(const kor_ime_t *ime) {
    if (ime->cho >= 0 && ime->jung >= 0)
        return 0xAC00U + (uint32_t)(ime->cho * 21 * 28 + ime->jung * 28 + ime->jong);
    if (ime->cho >= 0) return CHO_JAMO[ime->cho];
    if (ime->jung >= 0) return 0x314FU + (uint32_t)ime->jung;
    return 0;
}

static void ime_emit(kor_ime_t *ime, int pty_fd, int replace_prev) {
    if (replace_prev && ime->sent) send_pty(pty_fd, "\x7f", 1);
    uint32_t cp = ime_current_cp(ime);
    if (cp) { send_pty_cp(pty_fd, cp); ime->sent = 1; }
    else { ime->sent = 0; }
}

void ime_commit(kbd_state_t *kbd) {
    kbd->ime.cho = -1;
    kbd->ime.jung = -1;
    kbd->ime.jong = 0;
    kbd->ime.sent = 0;
}

static int ime_backspace(kbd_state_t *kbd, int pty_fd) {
    kor_ime_t *ime = &kbd->ime;
    if (!ime->sent) return 0;
    if (ime->jong > 0) {
        int f = 0, s = 0;
        if (split_jong(ime->jong, &f, &s)) ime->jong = f;
        else ime->jong = 0;
        ime_emit(ime, pty_fd, 1);
        return 1;
    }
    if (ime->jung >= 0) {
        int base = split_jung(ime->jung);
        if (base >= 0) { ime->jung = base; ime_emit(ime, pty_fd, 1); return 1; }
        ime->jung = -1;
        if (ime->cho >= 0) { ime_emit(ime, pty_fd, 1); return 1; }
    }
    send_pty(pty_fd, "\x7f", 1);
    ime_commit(kbd);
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

static void ime_feed_char(kbd_state_t *kbd, int pty_fd, char ch) {
    kor_ime_t *ime = &kbd->ime;
    int is_v = 0, idx = 0;
    if (!map_2bulsik(ch, &is_v, &idx)) {
        ime_commit(kbd);
        send_pty(pty_fd, &ch, 1);
        return;
    }
    if (!is_v) {
        if (ime->cho >= 0 && ime->jung >= 0) {
            if (ime->jong == 0) {
                int jg = CHO_TO_JONG[idx];
                if (jg > 0) { ime->jong = jg; ime_emit(ime, pty_fd, 1); return; }
            } else {
                int cj = combine_jong(ime->jong, idx);
                if (cj > 0) { ime->jong = cj; ime_emit(ime, pty_fd, 1); return; }
            }
        }
        ime_commit(kbd);
        ime->cho = idx;
        ime_emit(ime, pty_fd, 0);
    } else {
        if (ime->cho >= 0 && ime->jung < 0) {
            ime->jung = idx;
            ime_emit(ime, pty_fd, 1);
            return;
        }
        if (ime->cho >= 0 && ime->jung >= 0 && ime->jong == 0) {
            int cj = combine_jung(ime->jung, idx);
            if (cj >= 0) { ime->jung = cj; ime_emit(ime, pty_fd, 1); return; }
            ime_commit(kbd);
            ime->jung = idx;
            ime_emit(ime, pty_fd, 0);
            return;
        }
        if (ime->cho >= 0 && ime->jung >= 0 && ime->jong > 0) {
            int f = 0, next_cho = -1;
            if (split_jong(ime->jong, &f, &next_cho)) {
                ime->jong = f;
                ime_emit(ime, pty_fd, 1);
            } else {
                next_cho = JONG_TO_CHO[ime->jong];
                ime->jong = 0;
                ime_emit(ime, pty_fd, 1);
            }
            ime_commit(kbd);
            ime->cho = next_cho;
            ime->jung = idx;
            ime_emit(ime, pty_fd, 0);
            return;
        }
        if (ime->cho < 0 && ime->jung >= 0) {
            int cj = combine_jung(ime->jung, idx);
            if (cj >= 0) { ime->jung = cj; ime_emit(ime, pty_fd, 1); return; }
        }
        ime_commit(kbd);
        ime->jung = idx;
        ime_emit(ime, pty_fd, 0);
    }
}

/* ===== Layout-Derived Touch On-Screen Keyboard ===== */
static void add_key(kbd_state_t *kbd, int x, int y, int w, int h, int kind,
                    const char *label, const char *sym_label, const char *sym_shift_label,
                    const char *kor_label, const char *kor_shift_label,
                    char ch, char shift_ch, char sym_ch, char sym_shift_ch) {
    if (kbd->num_keys >= 64) return;
    vkey_t *k = &kbd->keys[kbd->num_keys++];
    k->x = x; k->y = y; k->w = w; k->h = h;
    k->kind = kind;
    k->label = label;
    k->sym_label = sym_label ? sym_label : label;
    k->sym_shift_label = sym_shift_label ? sym_shift_label : k->sym_label;
    k->kor_label = kor_label ? kor_label : label;
    k->kor_shift_label = kor_shift_label ? kor_shift_label : k->kor_label;
    k->ch = ch; k->shift_ch = shift_ch;
    k->sym_ch = sym_ch; k->sym_shift_ch = sym_shift_ch ? sym_shift_ch : sym_ch;
}

void kbd_init_layout(kbd_state_t *kbd, const layout_t *l) {
    kbd->num_keys = 0;
    kbd->pressed_key = -1;
    kbd->prev_pressed_key = -1;
    kbd->prev_layer_mask = -1;
    kbd->full_redraw = 1;
    kbd->dirty = 1;
    ime_commit(kbd);

    int fw = l->fb_w;
    int pad = (fw >= 900) ? 8 : 4;
    int top_pad = (l->fb_h >= 1200) ? 12 : 4;
    int avail_h = (l->fb_h - l->kbd_bottom_pad) - (l->kbd_y0 + top_pad);
    if (avail_h < 100) avail_h = 100;
    int gap = (avail_h >= 600) ? 14 : ((avail_h >= 300) ? 8 : 3);
    int usable_h = avail_h - 4 * gap;
    if (usable_h < 80) usable_h = 80;

    int h0    = (usable_h * 145) / 1000;
    int h_mid = (usable_h * 207) / 1000;
    int h4    = usable_h - h0 - 3 * h_mid;
    if (h0 < 14) h0 = 14;
    if (h_mid < 16) h_mid = 16;
    if (h4 < 16) h4 = 16;

    int y0 = l->kbd_y0 + top_pad;
    int y1 = y0 + h0 + gap;
    int y2 = y1 + h_mid + gap;
    int y3 = y2 + h_mid + gap;
    int y4 = y3 + h_mid + gap;

    static const char *r0_lbl[9] = {"ESC", "TAB", "CTL", "/", "-", "UP", "DN", "LT", "RT"};
    static const int r0_knd[9] = {K_ESC, K_TAB, K_CTRL, K_CHAR, K_CHAR, K_UP, K_DOWN, K_LEFT, K_RIGHT};
    static const char r0_ch[9] = {0, 0, 0, '/', '-', 0, 0, 0, 0};
    static const char r0_sy[9] = {0, 0, 0, '\\', '_', 0, 0, 0, 0};
    static const char r0_ss[9] = {0, 0, 0, '?', '~', 0, 0, 0, 0};
    int w0 = (fw - pad * 10) / 9;
    for (int i = 0; i < 9; i++) {
        const char *sl  = (i == 3) ? "\\" : (i == 4 ? "_" : r0_lbl[i]);
        const char *ssl = (i == 3) ? "?"  : (i == 4 ? "~" : sl);
        add_key(kbd, pad + i * (w0 + pad), y0, w0, h0, r0_knd[i],
                r0_lbl[i], sl, ssl, r0_lbl[i], sl, r0_ch[i], r0_sy[i], r0_sy[i], r0_ss[i]);
    }

    static const char *r1 = "qwertyuiop";
    static const char *r1s = "1234567890";
    static const char *r1k[10]  = {"ㅂ","ㅈ","ㄷ","ㄱ","ㅅ","ㅛ","ㅕ","ㅑ","ㅐ","ㅔ"};
    static const char *r1ks[10] = {"ㅃ","ㅉ","ㄸ","ㄲ","ㅆ","ㅛ","ㅕ","ㅑ","ㅒ","ㅖ"};
    static char r1l[10][2], r1sl[10][2];
    int w1 = (fw - pad * 11) / 10;
    for (int i = 0; i < 10; i++) {
        r1l[i][0] = r1[i]; r1l[i][1] = 0;
        r1sl[i][0] = r1s[i]; r1sl[i][1] = 0;
        add_key(kbd, pad + i * (w1 + pad), y1, w1, h_mid, K_CHAR,
                r1l[i], r1sl[i], r1sl[i], r1k[i], r1ks[i],
                r1[i], (char)(r1[i] - 32), r1s[i], r1s[i]);
    }

    static const char *r2 = "asdfghjkl";
    static const char *r2s = "!@#$%^&*(";
    static const char *r2k[9] = {"ㅁ","ㄴ","ㅇ","ㄹ","ㅎ","ㅗ","ㅓ","ㅏ","ㅣ"};
    static char r2l[9][2], r2sl[9][2];
    int w2 = (fw - pad * 10) / 9;
    for (int i = 0; i < 9; i++) {
        r2l[i][0] = r2[i]; r2l[i][1] = 0;
        r2sl[i][0] = r2s[i]; r2sl[i][1] = 0;
        add_key(kbd, pad + i * (w2 + pad), y2, w2, h_mid, K_CHAR,
                r2l[i], r2sl[i], r2sl[i], r2k[i], r2k[i],
                r2[i], (char)(r2[i] - 32), r2s[i], r2s[i]);
    }

    static const char *r3 = "zxcvbnm";
    static const char *r3s = ")_+=[];";
    static const char *r3ss = "`{}?<>~";
    static const char *r3k[7] = {"ㅋ","ㅌ","ㅊ","ㅍ","ㅠ","ㅜ","ㅡ"};
    static char r3l[7][2], r3sl[7][2], r3ssl[7][2];
    int sw = (fw * 126) / 1000;
    int bw = (fw * 137) / 1000;
    int w3 = (fw - sw - bw - pad * 10) / 7;
    int x = pad;
    add_key(kbd, x, y3, sw, h_mid, K_SHIFT, "SHF", "SHF", "SHF", "SHF", "SHF", 0, 0, 0, 0);
    x += sw + pad;
    for (int i = 0; i < 7; i++) {
        r3l[i][0] = r3[i]; r3l[i][1] = 0;
        r3sl[i][0] = r3s[i]; r3sl[i][1] = 0;
        r3ssl[i][0] = r3ss[i]; r3ssl[i][1] = 0;
        add_key(kbd, x, y3, w3, h_mid, K_CHAR,
                r3l[i], r3sl[i], r3ssl[i], r3k[i], r3k[i],
                r3[i], (char)(r3[i] - 32), r3s[i], r3ss[i]);
        x += w3 + pad;
    }
    add_key(kbd, x, y3, fw - x - pad, h_mid, K_BS, "BS", "BS", "BS", "BS", "BS", 0, 0, 0, 0);

    /* Bottom row: [123] [한/영] [,] [SPACE] [.] [:] [ENTER] */
    int bw_sym   = (fw * 109) / 1000;
    int bw_kor   = (fw * 109) / 1000;
    int bw_punc  = (fw * 70)  / 1000;
    int bw_enter = (fw * 189) / 1000;
    int bw_space = fw - (bw_sym + bw_kor + 3 * bw_punc + bw_enter + 8 * pad);
    if (bw_space < 40) bw_space = 40;

    int bx = pad;
    add_key(kbd, bx, y4, bw_sym, h4, K_SYM, "123", "ABC", "ABC", "123", "123", 0, 0, 0, 0);
    bx += bw_sym + pad;
    add_key(kbd, bx, y4, bw_kor, h4, K_KOR, "한/영", "한/영", "한/영", "한글", "한글", 0, 0, 0, 0);
    bx += bw_kor + pad;
    add_key(kbd, bx, y4, bw_punc, h4, K_CHAR, ",", "'", "`", ",", "<", ',', '<', '\'', '`');
    bx += bw_punc + pad;
    add_key(kbd, bx, y4, bw_space, h4, K_CHAR, "SPACE", "SPACE", "SPACE", "간격", "간격", ' ', ' ', ' ', ' ');
    bx += bw_space + pad;
    add_key(kbd, bx, y4, bw_punc, h4, K_CHAR, ".", "\"", "?", ".", ">", '.', '>', '"', '?');
    bx += bw_punc + pad;
    add_key(kbd, bx, y4, bw_punc, h4, K_CHAR, ":", "|", "~", ":", "~", ':', '~', '|', '~');
    bx += bw_punc + pad;
    add_key(kbd, bx, y4, fw - bx - pad, h4, K_ENTER, "ENTER", "ENTER", "ENTER", "ENTER", "ENTER", 0, 0, 0, 0);
}

static void kbd_render_one_key(fb_state_t *fb, const layout_t *l,
                               const kbd_state_t *kbd, int idx) {
    if (idx < 0 || idx >= kbd->num_keys) return;
    int base_sc = (l->fb_w >= 800) ? 2 : 1;
    const vkey_t *k = &kbd->keys[idx];
    int active = (idx == kbd->pressed_key) ||
                 (k->kind == K_SHIFT && kbd->shift) ||
                 (k->kind == K_SYM && kbd->sym) ||
                 (k->kind == K_KOR && kbd->kor) ||
                 (k->kind == K_CTRL && kbd->ctrl);
    uint32_t bg = 0xFF252C38U, bd = 0xFF3F4A5EU, fg = COL_DEF_FG;
    if (k->kind == K_ENTER) { bg = 0xFF1F4A38U; bd = COL_ACCENT_GREEN; fg = COL_ACCENT_GREEN; }
    else if (k->kind == K_BS) { bg = 0xFF3D252CU; bd = COL_ACCENT_RED; fg = COL_ACCENT_RED; }
    else if (k->kind == K_KOR && kbd->kor) { bg = 0xFF1E4C6EU; bd = COL_ACCENT_BLUE; fg = 0xFFFFFFFFU; }
    else if (k->kind != K_CHAR) { bg = 0xFF1D2430U; }
    if (active && !(k->kind == K_KOR && kbd->kor)) {
        bg = 0xFF4C78A8U; bd = 0xFFFFFFFFU; fg = 0xFFFFFFFFU;
    }

    fill_rect(fb, k->x, k->y, k->w, k->h, bg);
    draw_rect_border(fb, k->x, k->y, k->w, k->h, 2, bd);

    char tmp[16];
    const char *lbl;
    if (kbd->sym) lbl = kbd->shift ? k->sym_shift_label : k->sym_label;
    else if (kbd->kor) lbl = kbd->shift ? k->kor_shift_label : k->kor_label;
    else {
        lbl = k->label;
        if (kbd->shift && k->kind == K_CHAR && k->shift_ch && strlen(lbl) == 1) {
            tmp[0] = k->shift_ch; tmp[1] = '\0'; lbl = tmp;
        }
    }
    int dcols = utf8_display_cols(lbl);
    int sc = (dcols <= 2 && k->kind == K_CHAR && k->ch != ' ') ? (base_sc + 1) : base_sc;
    int tw = dcols * 8 * sc;
    int th = 16 * sc;
    draw_str_utf8(fb, k->x + (k->w - tw) / 2, k->y + (k->h - th) / 2, lbl, sc, fg, bg, 0);
}

void kbd_render(fb_state_t *fb, const layout_t *l, kbd_state_t *kbd, int *dirty_y0, int *dirty_y1) {
    int layer_mask = (kbd->shift ? 1 : 0) | (kbd->sym ? 2 : 0) |
                     (kbd->kor ? 4 : 0) | (kbd->ctrl ? 8 : 0);
    int y0 = l->fb_h, y1 = 0;

    if (kbd->full_redraw || layer_mask != kbd->prev_layer_mask) {
        fill_rect(fb, 0, l->kbd_y0, l->fb_w, l->fb_h - l->kbd_y0, 0xFF141820U);
        fill_rect(fb, 0, l->kbd_y0, l->fb_w, 3, COL_BAR_DIV);
        for (int i = 0; i < kbd->num_keys; i++) {
            kbd_render_one_key(fb, l, kbd, i);
        }
        y0 = l->kbd_y0;
        y1 = l->fb_h;
        kbd->full_redraw = 0;
    } else if (kbd->pressed_key != kbd->prev_pressed_key) {
        /* Partial dirty-key redraw: update only the 1-2 changed keys (zero full-kbd wipe) */
        int changed[2] = { kbd->prev_pressed_key, kbd->pressed_key };
        for (int c = 0; c < 2; c++) {
            int idx = changed[c];
            if (idx >= 0 && idx < kbd->num_keys) {
                kbd_render_one_key(fb, l, kbd, idx);
                int ky0 = kbd->keys[idx].y;
                int ky1 = kbd->keys[idx].y + kbd->keys[idx].h;
                if (ky0 < y0) y0 = ky0;
                if (ky1 > y1) y1 = ky1;
            }
        }
    }

    kbd->prev_pressed_key = kbd->pressed_key;
    kbd->prev_layer_mask = layer_mask;
    kbd->dirty = 0;
    if (dirty_y0) *dirty_y0 = y0;
    if (dirty_y1) *dirty_y1 = y1;
}

void kbd_handle_touch_tap(kbd_state_t *kbd, fb_state_t *fb, const layout_t *l,
                          int tx, int ty, int pty_fd, int app_cursor) {
    if (ty < l->bar_h + 2 && tx >= l->off_x - 16) {
        ime_commit(kbd);
        drm_set_power(fb, 0);
        return;
    }
    for (int i = 0; i < kbd->num_keys; i++) {
        vkey_t *k = &kbd->keys[i];
        if (tx >= k->x && tx < k->x + k->w && ty >= k->y && ty < k->y + k->h) {
            kbd->pressed_key = i;
            kbd->dirty = 1;
            switch (k->kind) {
                case K_SHIFT: kbd->shift = !kbd->shift; return;
                case K_SYM:   ime_commit(kbd); kbd->sym = !kbd->sym; kbd->shift = 0; return;
                case K_KOR:   ime_commit(kbd); kbd->kor = !kbd->kor; kbd->sym = 0; kbd->shift = 0; return;
                case K_CTRL:  ime_commit(kbd); kbd->ctrl = !kbd->ctrl; return;
                case K_BS:
                    if (!(kbd->kor && ime_backspace(kbd, pty_fd))) send_pty(pty_fd, "\x7f", 1);
                    return;
                case K_ENTER: ime_commit(kbd); send_pty(pty_fd, "\r", 1); return;
                case K_ESC:   ime_commit(kbd); send_pty(pty_fd, "\x1b", 1); return;
                case K_TAB:   ime_commit(kbd); send_pty(pty_fd, "\t", 1); return;
                case K_UP:    ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOA" : "\x1b[A", 3); return;
                case K_DOWN:  ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOB" : "\x1b[B", 3); return;
                case K_RIGHT: ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOC" : "\x1b[C", 3); return;
                case K_LEFT:  ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOD" : "\x1b[D", 3); return;
                case K_CHAR: {
                    char out = kbd->sym
                        ? (kbd->shift ? k->sym_shift_ch : k->sym_ch)
                        : (kbd->shift ? k->shift_ch : k->ch);
                    if (kbd->ctrl && out >= 'a' && out <= 'z') {
                        ime_commit(kbd);
                        out = (char)(out - 'a' + 1);
                        send_pty(pty_fd, &out, 1);
                    } else if (kbd->ctrl && out >= 'A' && out <= 'Z') {
                        ime_commit(kbd);
                        out = (char)(out - 'A' + 1);
                        send_pty(pty_fd, &out, 1);
                    } else if (kbd->kor && !kbd->sym && !kbd->ctrl) {
                        ime_feed_char(kbd, pty_fd, out);
                    } else {
                        ime_commit(kbd);
                        send_pty(pty_fd, &out, 1);
                    }
                    kbd->shift = 0;
                    kbd->ctrl = 0;
                    return;
                }
                default:
                    return;
            }
        }
    }
}

/* ===== Physical USB / Bluetooth Keyboard Handling ===== */
static char keycode_to_ascii(uint16_t code, int shift) {
    static const char num_u[10] = "1234567890";
    static const char num_s[10] = "!@#$%^&*()";
    if (code >= KEY_1 && code <= KEY_0) return shift ? num_s[code - KEY_1] : num_u[code - KEY_1];
    switch (code) {
        case KEY_Q: return shift ? 'Q' : 'q';
        case KEY_W: return shift ? 'W' : 'w';
        case KEY_E: return shift ? 'E' : 'e';
        case KEY_R: return shift ? 'R' : 'r';
        case KEY_T: return shift ? 'T' : 't';
        case KEY_Y: return shift ? 'Y' : 'y';
        case KEY_U: return shift ? 'U' : 'u';
        case KEY_I: return shift ? 'I' : 'i';
        case KEY_O: return shift ? 'O' : 'o';
        case KEY_P: return shift ? 'P' : 'p';
        case KEY_A: return shift ? 'A' : 'a';
        case KEY_S: return shift ? 'S' : 's';
        case KEY_D: return shift ? 'D' : 'd';
        case KEY_F: return shift ? 'F' : 'f';
        case KEY_G: return shift ? 'G' : 'g';
        case KEY_H: return shift ? 'H' : 'h';
        case KEY_J: return shift ? 'J' : 'j';
        case KEY_K: return shift ? 'K' : 'k';
        case KEY_L: return shift ? 'L' : 'l';
        case KEY_Z: return shift ? 'Z' : 'z';
        case KEY_X: return shift ? 'X' : 'x';
        case KEY_C: return shift ? 'C' : 'c';
        case KEY_V: return shift ? 'V' : 'v';
        case KEY_B: return shift ? 'B' : 'b';
        case KEY_N: return shift ? 'N' : 'n';
        case KEY_M: return shift ? 'M' : 'm';
        case KEY_MINUS: return shift ? '_' : '-';
        case KEY_EQUAL: return shift ? '+' : '=';
        case KEY_LEFTBRACE: return shift ? '{' : '[';
        case KEY_RIGHTBRACE: return shift ? '}' : ']';
        case KEY_BACKSLASH: return shift ? '|' : '\\';
        case KEY_SEMICOLON: return shift ? ':' : ';';
        case KEY_APOSTROPHE: return shift ? '"' : '\'';
        case KEY_GRAVE: return shift ? '~' : '`';
        case KEY_COMMA: return shift ? '<' : ',';
        case KEY_DOT: return shift ? '>' : '.';
        case KEY_SLASH: return shift ? '?' : '/';
        case KEY_SPACE: return ' ';
        default: return 0;
    }
}

void kbd_handle_hw_key(kbd_state_t *kbd, fb_state_t *fb, uint16_t code,
                       int32_t val, int pty_fd, int app_cursor) {
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) { kbd->hw_shift = (val != 0); return; }
    if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL)   { kbd->hw_ctrl = (val != 0); return; }
    if (code == KEY_RIGHTALT) {
        if (val == 1) {
            ime_commit(kbd);
            kbd->kor = !kbd->kor;
            kbd->dirty = 1;
        }
        return;
    }
#ifdef KEY_HANGEUL
    if (code == KEY_HANGEUL && val == 1) {
        ime_commit(kbd);
        kbd->kor = !kbd->kor;
        kbd->dirty = 1;
        return;
    }
#endif
    if (val != 1 && val != 2) return;

    if (code == KEY_POWER && val == 1) {
        ime_commit(kbd);
        drm_set_power(fb, !fb->screen_on);
        return;
    }
    if (code == KEY_VOLUMEUP) {
        if (!fb->screen_on) drm_set_power(fb, 1);
        fb->brightness += 25;
        if (fb->brightness > 255) fb->brightness = 255;
        set_backlight(fb->brightness);
        return;
    }
    if (code == KEY_VOLUMEDOWN) {
        fb->brightness -= 25;
        if (fb->brightness < 15) fb->brightness = 15;
        if (fb->screen_on) set_backlight(fb->brightness);
        return;
    }

    if (code == KEY_SPACE && kbd->hw_shift && val == 1) {
        ime_commit(kbd);
        kbd->kor = !kbd->kor;
        kbd->dirty = 1;
        return;
    }

    switch (code) {
        case KEY_ENTER: case KEY_KPENTER: ime_commit(kbd); send_pty(pty_fd, "\r", 1); return;
        case KEY_BACKSPACE:
            if (!(kbd->kor && ime_backspace(kbd, pty_fd))) send_pty(pty_fd, "\x7f", 1);
            return;
        case KEY_TAB:      ime_commit(kbd); send_pty(pty_fd, "\t", 1); return;
        case KEY_ESC:      ime_commit(kbd); send_pty(pty_fd, "\x1b", 1); return;
        case KEY_UP:       ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOA" : "\x1b[A", 3); return;
        case KEY_DOWN:     ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOB" : "\x1b[B", 3); return;
        case KEY_RIGHT:    ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOC" : "\x1b[C", 3); return;
        case KEY_LEFT:     ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOD" : "\x1b[D", 3); return;
        case KEY_HOME:     ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOH" : "\x1b[H", 3); return;
        case KEY_END:      ime_commit(kbd); send_pty(pty_fd, app_cursor ? "\x1bOF" : "\x1b[F", 3); return;
        case KEY_PAGEUP:   ime_commit(kbd); send_pty(pty_fd, "\x1b[5~", 4); return;
        case KEY_PAGEDOWN: ime_commit(kbd); send_pty(pty_fd, "\x1b[6~", 4); return;
        case KEY_DELETE:   ime_commit(kbd); send_pty(pty_fd, "\x1b[3~", 4); return;
        default: break;
    }

    char c = keycode_to_ascii(code, kbd->hw_shift);
    if (c) {
        if (kbd->hw_ctrl) {
            ime_commit(kbd);
            if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 1);
            else if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 1);
            else if (c == '[') c = 0x1B;
            else if (c == '\\') c = 0x1C;
            else if (c == ']') c = 0x1D;
            else if (c == ' ') c = 0x00;
            send_pty(pty_fd, &c, 1);
        } else if (kbd->kor) {
            ime_feed_char(kbd, pty_fd, c);
        } else {
            ime_commit(kbd);
            send_pty(pty_fd, &c, 1);
        }
    }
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

void kbd_rescan_hw_keyboards(kbd_state_t *kbd) {
    if (kbd->n_kbds >= MAX_HW_KBDS) return;
    DIR *d = opendir("/dev/input");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && kbd->n_kbds < MAX_HW_KBDS) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char path[300];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int already = 0;
        for (int i = 0; i < kbd->n_kbds; i++) {
            if (strcmp(kbd->kbd_paths[i], path) == 0) { already = 1; break; }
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
            (keybits[KEY_A / (8 * sizeof(unsigned long))] &
             (1UL << (KEY_A % (8 * sizeof(unsigned long)))))) {
            (void)ioctl(fd, EVIOCGRAB, 1);
            kbd->kbd_fds[kbd->n_kbds] = fd;
            snprintf(kbd->kbd_paths[kbd->n_kbds], sizeof(kbd->kbd_paths[0]), "%s", path);
            kbd->n_kbds++;
            continue;
        }
        close(fd);
    }
    closedir(d);
}

void kbd_open_inputs(kbd_state_t *kbd) {
    kbd->ts_fd  = open_input_by_name("sec_touchscreen");
    kbd->pwr_fd = open_input_by_name("qpnp_pon");
    kbd->vol_fd = open_input_by_name("gpio_keys");
    kbd->n_kbds = 0;
    for (int i = 0; i < MAX_HW_KBDS; i++) {
        kbd->kbd_fds[i] = -1;
        kbd->kbd_paths[i][0] = '\0';
    }
    kbd_rescan_hw_keyboards(kbd);
}

void kbd_drop_hw_keyboard(kbd_state_t *kbd, int idx) {
    if (idx < 0 || idx >= kbd->n_kbds) return;
    if (kbd->kbd_fds[idx] >= 0) {
        (void)ioctl(kbd->kbd_fds[idx], EVIOCGRAB, 0);
        close(kbd->kbd_fds[idx]);
    }
    for (int j = idx; j < kbd->n_kbds - 1; j++) {
        kbd->kbd_fds[j] = kbd->kbd_fds[j + 1];
        memcpy(kbd->kbd_paths[j], kbd->kbd_paths[j + 1], sizeof(kbd->kbd_paths[j]));
    }
    kbd->n_kbds--;
    kbd->kbd_fds[kbd->n_kbds] = -1;
    kbd->kbd_paths[kbd->n_kbds][0] = '\0';
    kbd->hw_shift = 0;
    kbd->hw_ctrl = 0;
}

void kbd_close_inputs(kbd_state_t *kbd) {
    while (kbd->n_kbds > 0) {
        kbd_drop_hw_keyboard(kbd, kbd->n_kbds - 1);
    }
    if (kbd->ts_fd >= 0)  { close(kbd->ts_fd);  kbd->ts_fd = -1; }
    if (kbd->pwr_fd >= 0) { close(kbd->pwr_fd); kbd->pwr_fd = -1; }
    if (kbd->vol_fd >= 0) { close(kbd->vol_fd); kbd->vol_fd = -1; }
}
