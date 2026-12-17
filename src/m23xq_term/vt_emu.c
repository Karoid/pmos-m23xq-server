/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * vt_emu.c - VT100 / xterm-256color / TrueColor terminal emulator with
 *            DECSTBM scroll regions, deferred wrap, colon+semicolon SGR,
 *            synchronized output timeout guard, and strict private CSI isolation.
 */
#define _GNU_SOURCE
#include "m23xq_term.h"

#include <stdio.h>
#include <string.h>

static const uint32_t ANSI16[16] = {
    0xFF10141AU, 0xFFE06C75U, 0xFF98C379U, 0xFFE5C07BU,
    0xFF61AFEFU, 0xFFC678DDU, 0xFF56B6C2U, 0xFFABB2BFU,
    0xFF5C6370U, 0xFFFF7A85U, 0xFFB5E890U, 0xFFFFD68AU,
    0xFF7CC4FFU, 0xFFE091FFU, 0xFF7ADBE6U, 0xFFFFFFFFU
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
    return COL_DEF_FG;
}

static void vt_clamp_cursor(vt_state_t *vt) {
    if (vt->cy < 0) vt->cy = 0;
    if (vt->cy >= vt->rows) vt->cy = vt->rows - 1;
    if (vt->cx < 0) vt->cx = 0;
    if (vt->cx >= vt->cols) vt->cx = vt->cols - 1;
}

static void vt_clear_row(vt_state_t *vt, int r) {
    if (r < 0 || r >= vt->rows) return;
    for (int c = 0; c < vt->cols; c++) {
        vt->cells[r][c] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
    }
}

static void vt_clear_all(vt_state_t *vt) {
    for (int r = 0; r < vt->rows; r++) vt_clear_row(vt, r);
    vt->cx = 0;
    vt->cy = 0;
    vt->wrap_pending = 0;
    vt->scroll_top = 0;
    vt->scroll_bot = vt->rows - 1;
    vt->dirty = 1;
}

void vt_init(vt_state_t *vt, int cols, int rows) {
    memset(vt, 0, sizeof(*vt));
    if (cols < 20) cols = 20;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    if (rows < 6) rows = 6;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    vt->cols = cols;
    vt->rows = rows;
    vt_reset(vt);
}

void vt_reset(vt_state_t *vt) {
    int cols = vt->cols;
    int rows = vt->rows;
    memset(vt, 0, sizeof(*vt));
    vt->cols = cols;
    vt->rows = rows;
    vt->cursor_visible = 1;
    vt->cur_fg = COL_DEF_FG;
    vt->cur_bg = COL_DEF_BG;
    vt_clear_all(vt);
    memcpy(vt->alt_cells, vt->cells, sizeof(vt->cells));
}

static void vt_scroll_region_up(vt_state_t *vt, int top, int bot, int n) {
    if (top < 0) top = 0;
    if (bot >= vt->rows) bot = vt->rows - 1;
    if (top > bot || n <= 0) return;
    int span = bot - top + 1;
    if (n >= span) {
        for (int r = top; r <= bot; r++) vt_clear_row(vt, r);
    } else {
        memmove(&vt->cells[top][0], &vt->cells[top + n][0],
                sizeof(vt->cells[0]) * (size_t)(span - n));
        for (int r = bot - n + 1; r <= bot; r++) vt_clear_row(vt, r);
    }
    vt->dirty = 1;
}

static void vt_scroll_region_down(vt_state_t *vt, int top, int bot, int n) {
    if (top < 0) top = 0;
    if (bot >= vt->rows) bot = vt->rows - 1;
    if (top > bot || n <= 0) return;
    int span = bot - top + 1;
    if (n >= span) {
        for (int r = top; r <= bot; r++) vt_clear_row(vt, r);
    } else {
        memmove(&vt->cells[top + n][0], &vt->cells[top][0],
                sizeof(vt->cells[0]) * (size_t)(span - n));
        for (int r = top; r < top + n; r++) vt_clear_row(vt, r);
    }
    vt->dirty = 1;
}

static void vt_newline(vt_state_t *vt) {
    vt->wrap_pending = 0;
    if (vt->cy == vt->scroll_bot) {
        vt_scroll_region_up(vt, vt->scroll_top, vt->scroll_bot, 1);
    } else if (vt->cy < vt->rows - 1) {
        vt->cy++;
    }
}

static void vt_handle_osc(vt_state_t *vt, int pty_fd) {
    vt->osc_buf[vt->osc_len] = '\0';
    if (strcmp(vt->osc_buf, "11;?") == 0) {
        const char *reply = "\x1b]11;rgb:1010/1414/1a1a\x07";
        send_pty(pty_fd, reply, strlen(reply));
    } else if (strcmp(vt->osc_buf, "10;?") == 0) {
        const char *reply = "\x1b]10;rgb:ecec/efef/f4f4\x07";
        send_pty(pty_fd, reply, strlen(reply));
    }
}

static void vt_put_cp(vt_state_t *vt, uint32_t cp) {
    int w = is_wide_cp(cp) ? 2 : 1;
    if (vt->wrap_pending) {
        vt->wrap_pending = 0;
        vt->cx = 0;
        vt_newline(vt);
    }
    vt_clamp_cursor(vt);
    if (w == 2 && vt->cx >= vt->cols - 1) {
        vt->cells[vt->cy][vt->cx] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
        vt->cx = 0;
        vt_newline(vt);
    }
    uint32_t fg = vt->cur_fg;
    uint32_t bg = vt->cur_bg;
    if (vt->cur_dim) fg = blend_dim(fg, bg);
    if (vt->cur_rev) { uint32_t t = fg; fg = bg; bg = t; }

    if (vt->cells[vt->cy][vt->cx].width == 0 && vt->cx > 0) {
        vt->cells[vt->cy][vt->cx - 1].cp = ' ';
        vt->cells[vt->cy][vt->cx - 1].width = 1;
    }
    if (w == 1 && vt->cells[vt->cy][vt->cx].width == 2 && vt->cx + 1 < vt->cols) {
        vt->cells[vt->cy][vt->cx + 1].cp = ' ';
        vt->cells[vt->cy][vt->cx + 1].width = 1;
    }

    vt->cells[vt->cy][vt->cx] = (vt_cell_t){ cp, fg, bg, (uint8_t)w };
    if (w == 2 && vt->cx + 1 < vt->cols) {
        if (vt->cells[vt->cy][vt->cx + 1].width == 2 && vt->cx + 2 < vt->cols) {
            vt->cells[vt->cy][vt->cx + 2].cp = ' ';
            vt->cells[vt->cy][vt->cx + 2].width = 1;
        }
        vt->cells[vt->cy][vt->cx + 1] = (vt_cell_t){ 0, fg, bg, 0 };
    }

    if (vt->cx + w >= vt->cols) {
        vt->cx = vt->cols - 1;
        vt->wrap_pending = 1;
    } else {
        vt->cx += w;
    }
    vt->dirty = 1;
}

static int parse_int_clamped(const char *s, const char *end) {
    int val = 0;
    while (s < end && *s >= '0' && *s <= '9') {
        val = val * 10 + (*s - '0');
        if (val > 9999) val = 9999;
        s++;
    }
    return val;
}

static void vt_handle_sgr(vt_state_t *vt, const char *buf) {
    if (!buf[0]) {
        vt->cur_fg = COL_DEF_FG;
        vt->cur_bg = COL_DEF_BG;
        vt->cur_bold = 0;
        vt->cur_dim = 0;
        vt->cur_rev = 0;
        return;
    }

    /* Split by ';' into up to 16 parameter tokens; each token may contain ':' subparams */
    const char *tok_s[16];
    const char *tok_e[16];
    int ntok = 0;
    const char *p = buf;
    while (ntok < 16) {
        const char *start = p;
        while (*p && *p != ';') p++;
        tok_s[ntok] = start;
        tok_e[ntok] = p;
        ntok++;
        if (*p == ';') p++;
        else break;
    }

    for (int i = 0; i < ntok; i++) {
        /* Parse optional colon subparameters within this token */
        int subs[8] = {0};
        int nsub = 0;
        const char *q = tok_s[i];
        while (nsub < 8) {
            const char *ss = q;
            while (q < tok_e[i] && *q != ':') q++;
            subs[nsub++] = (ss == q) ? -1 : parse_int_clamped(ss, q);
            if (q < tok_e[i] && *q == ':') q++;
            else break;
        }
        int v = (subs[0] < 0) ? 0 : subs[0];

        /* Handle ISO 8613-6 colon-delimited extended colors: 38:2[:cs]:r:g:b / 38:5:idx */
        if ((v == 38 || v == 48) && nsub >= 3) {
            uint32_t *dst = (v == 38) ? &vt->cur_fg : &vt->cur_bg;
            if (subs[1] == 5 && subs[2] >= 0) {
                *dst = xterm256_to_rgb(subs[2]);
                continue;
            }
            if (subs[1] == 2) {
                int r = 0, g = 0, b = 0;
                if (nsub >= 6) {
                    /* 38:2:colorspace:r:g:b */
                    r = subs[3] >= 0 ? subs[3] : 0;
                    g = subs[4] >= 0 ? subs[4] : 0;
                    b = subs[5] >= 0 ? subs[5] : 0;
                } else if (nsub >= 5) {
                    /* 38:2:r:g:b */
                    r = subs[2] >= 0 ? subs[2] : 0;
                    g = subs[3] >= 0 ? subs[3] : 0;
                    b = subs[4] >= 0 ? subs[4] : 0;
                }
                *dst = 0xFF000000U | (((uint32_t)(r & 0xFF)) << 16) |
                       (((uint32_t)(g & 0xFF)) << 8) | ((uint32_t)(b & 0xFF));
                continue;
            }
        }

        if (v == 0) {
            vt->cur_fg = COL_DEF_FG;
            vt->cur_bg = COL_DEF_BG;
            vt->cur_bold = 0;
            vt->cur_dim = 0;
            vt->cur_rev = 0;
        } else if (v == 1) {
            vt->cur_bold = 1;
        } else if (v == 2) {
            vt->cur_dim = 1;
        } else if (v == 22) {
            vt->cur_bold = 0;
            vt->cur_dim = 0;
        } else if (v == 7) {
            vt->cur_rev = 1;
        } else if (v == 27) {
            vt->cur_rev = 0;
        } else if (v >= 30 && v <= 37) {
            vt->cur_fg = ANSI16[(v - 30) + (vt->cur_bold ? 8 : 0)];
        } else if (v == 39) {
            vt->cur_fg = COL_DEF_FG;
        } else if (v >= 40 && v <= 47) {
            vt->cur_bg = ANSI16[v - 40];
        } else if (v == 49) {
            vt->cur_bg = COL_DEF_BG;
        } else if (v >= 90 && v <= 97) {
            vt->cur_fg = ANSI16[v - 90 + 8];
        } else if (v >= 100 && v <= 107) {
            vt->cur_bg = ANSI16[v - 100 + 8];
        } else if ((v == 38 || v == 48) && i + 2 < ntok) {
            int mode = parse_int_clamped(tok_s[i + 1], tok_e[i + 1]);
            uint32_t *dst = (v == 38) ? &vt->cur_fg : &vt->cur_bg;
            if (mode == 5) {
                int idx = parse_int_clamped(tok_s[i + 2], tok_e[i + 2]);
                *dst = xterm256_to_rgb(idx);
                i += 2;
            } else if (mode == 2 && i + 4 < ntok) {
                uint32_t r = (uint32_t)(parse_int_clamped(tok_s[i + 2], tok_e[i + 2]) & 0xFF);
                uint32_t g = (uint32_t)(parse_int_clamped(tok_s[i + 3], tok_e[i + 3]) & 0xFF);
                uint32_t b = (uint32_t)(parse_int_clamped(tok_s[i + 4], tok_e[i + 4]) & 0xFF);
                *dst = 0xFF000000U | (r << 16) | (g << 8) | b;
                i += 4;
            }
        }
    }
}

static void vt_handle_csi(vt_state_t *vt, int pty_fd, char cmd, int64_t now_ms) {
    const char *p = vt->csi_buf;
    char priv = 0;
    if (*p == '?' || *p == '>' || *p == '<' || *p == '=') {
        priv = *p++;
    }

    if (priv == 0 && cmd == 'm') {
        vt_handle_sgr(vt, p);
        vt->dirty = 1;
        return;
    }

    int params[16] = {0};
    int nparams = 0;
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
        if (*p == ';') {
            if (nparams == 0 && nparams < 16) nparams = 1;
            p++;
        } else {
            break;
        }
    }
    int p0 = (nparams > 0) ? params[0] : 0;
    int p1 = (nparams > 1) ? params[1] : 0;
    vt_clamp_cursor(vt);

    /* Strict private CSI isolation: never fall through to standard commands */
    if (priv != 0) {
        if (priv == '?' && (cmd == 'h' || cmd == 'l')) {
            for (int i = 0; i < nparams; i++) {
                int m = params[i];
                if (m == 25) {
                    vt->cursor_visible = (cmd == 'h');
                    vt->dirty = 1;
                } else if (m == 2026) {
                    vt->sync_update = (cmd == 'h');
                    vt->sync_start_ms = vt->sync_update ? now_ms : 0;
                } else if (m == 1049 || m == 47 || m == 1047) {
                    if (cmd == 'h' && !vt->in_alt) {
                        memcpy(vt->alt_cells, vt->cells, sizeof(vt->cells));
                        vt->alt_saved_cx = vt->cx;
                        vt->alt_saved_cy = vt->cy;
                        vt->in_alt = 1;
                        vt_clear_all(vt);
                    } else if (cmd == 'l' && vt->in_alt) {
                        memcpy(vt->cells, vt->alt_cells, sizeof(vt->cells));
                        vt->cx = vt->alt_saved_cx;
                        vt->cy = vt->alt_saved_cy;
                        vt->in_alt = 0;
                        vt->scroll_top = 0;
                        vt->scroll_bot = vt->rows - 1;
                        vt->wrap_pending = 0;
                        vt_clamp_cursor(vt);
                        vt->dirty = 1;
                    }
                }
            }
        }
        return;
    }

    switch (cmd) {
        case 'H': case 'f':
            vt->cy = (p0 > 0 ? p0 - 1 : 0);
            vt->cx = (p1 > 0 ? p1 - 1 : 0);
            vt->wrap_pending = 0;
            vt_clamp_cursor(vt);
            break;
        case 'A': vt->cy -= (p0 > 0 ? p0 : 1); vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 'B': vt->cy += (p0 > 0 ? p0 : 1); vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 'C': vt->cx += (p0 > 0 ? p0 : 1); vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 'D': vt->cx -= (p0 > 0 ? p0 : 1); vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 'E': vt->cy += (p0 > 0 ? p0 : 1); vt->cx = 0; vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 'F': vt->cy -= (p0 > 0 ? p0 : 1); vt->cx = 0; vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 'G': vt->cx = (p0 > 0 ? p0 - 1 : 0); vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 'd': vt->cy = (p0 > 0 ? p0 - 1 : 0); vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 's': vt->saved_cx = vt->cx; vt->saved_cy = vt->cy; break;
        case 'u': vt->cx = vt->saved_cx; vt->cy = vt->saved_cy; vt->wrap_pending = 0; vt_clamp_cursor(vt); break;
        case 'r': {
            int top = (p0 > 0) ? (p0 - 1) : 0;
            int bot = (p1 > 0) ? (p1 - 1) : (vt->rows - 1);
            if (top < 0) top = 0;
            if (bot >= vt->rows) bot = vt->rows - 1;
            if (top < bot) {
                vt->scroll_top = top;
                vt->scroll_bot = bot;
            } else {
                vt->scroll_top = 0;
                vt->scroll_bot = vt->rows - 1;
            }
            vt->cx = 0;
            vt->cy = 0;
            vt->wrap_pending = 0;
            break;
        }
        case 'S': vt_scroll_region_up(vt, vt->scroll_top, vt->scroll_bot, p0 > 0 ? p0 : 1); break;
        case 'T': vt_scroll_region_down(vt, vt->scroll_top, vt->scroll_bot, p0 > 0 ? p0 : 1); break;
        case 'J':
            if (p0 == 2 || p0 == 3) {
                for (int r = 0; r < vt->rows; r++) vt_clear_row(vt, r);
            } else if (p0 == 0) {
                for (int c = vt->cx; c < vt->cols; c++)
                    vt->cells[vt->cy][c] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
                for (int r = vt->cy + 1; r < vt->rows; r++) vt_clear_row(vt, r);
            } else if (p0 == 1) {
                for (int r = 0; r < vt->cy; r++) vt_clear_row(vt, r);
                for (int c = 0; c <= vt->cx && c < vt->cols; c++)
                    vt->cells[vt->cy][c] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
            }
            break;
        case 'K':
            if (p0 == 0) {
                for (int c = vt->cx; c < vt->cols; c++)
                    vt->cells[vt->cy][c] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
            } else if (p0 == 1) {
                for (int c = 0; c <= vt->cx && c < vt->cols; c++)
                    vt->cells[vt->cy][c] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
            } else if (p0 == 2) {
                vt_clear_row(vt, vt->cy);
            }
            break;
        case 'X': {
            int n = (p0 > 0 ? p0 : 1);
            for (int c = vt->cx; c < vt->cols && c < vt->cx + n; c++)
                vt->cells[vt->cy][c] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
            break;
        }
        case 'P': {
            int n = (p0 > 0 ? p0 : 1);
            if (n > vt->cols - vt->cx) n = vt->cols - vt->cx;
            if (n > 0) {
                memmove(&vt->cells[vt->cy][vt->cx], &vt->cells[vt->cy][vt->cx + n],
                        sizeof(vt_cell_t) * (size_t)(vt->cols - vt->cx - n));
                for (int c = vt->cols - n; c < vt->cols; c++)
                    vt->cells[vt->cy][c] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
            }
            break;
        }
        case '@': {
            int n = (p0 > 0 ? p0 : 1);
            if (n > vt->cols - vt->cx) n = vt->cols - vt->cx;
            if (n > 0) {
                memmove(&vt->cells[vt->cy][vt->cx + n], &vt->cells[vt->cy][vt->cx],
                        sizeof(vt_cell_t) * (size_t)(vt->cols - vt->cx - n));
                for (int c = vt->cx; c < vt->cx + n; c++)
                    vt->cells[vt->cy][c] = (vt_cell_t){ ' ', COL_DEF_FG, COL_DEF_BG, 1 };
            }
            break;
        }
        case 'L':
            if (vt->cy >= vt->scroll_top && vt->cy <= vt->scroll_bot)
                vt_scroll_region_down(vt, vt->cy, vt->scroll_bot, p0 > 0 ? p0 : 1);
            break;
        case 'M':
            if (vt->cy >= vt->scroll_top && vt->cy <= vt->scroll_bot)
                vt_scroll_region_up(vt, vt->cy, vt->scroll_bot, p0 > 0 ? p0 : 1);
            break;
        case 'c':
            if (p0 == 0) {
                const char *da = "\x1b[?62;22c";
                send_pty(pty_fd, da, strlen(da));
            }
            break;
        case 'n':
            if (p0 == 6) {
                char dsr[32];
                int len = snprintf(dsr, sizeof(dsr), "\x1b[%d;%dR", vt->cy + 1, vt->cx + 1);
                if (len > 0) send_pty(pty_fd, dsr, (size_t)len);
            }
            break;
        default:
            break;
    }
    vt_clamp_cursor(vt);
    vt->dirty = 1;
}

void vt_feed(vt_state_t *vt, int pty_fd, const char *buf, size_t n, int64_t now_ms) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)buf[i];
        if (vt->esc_state == 1) {
            if (c == '[') { vt->esc_state = 2; vt->csi_len = 0; vt->csi_buf[0] = '\0'; }
            else if (c == ']') { vt->esc_state = 3; vt->osc_len = 0; vt->osc_buf[0] = '\0'; }
            else if (c == '(' || c == ')') { vt->esc_state = 4; }
            else if (c == 'M') {
                vt->wrap_pending = 0;
                if (vt->cy == vt->scroll_top) vt_scroll_region_down(vt, vt->scroll_top, vt->scroll_bot, 1);
                else if (vt->cy > 0) vt->cy--;
                vt->esc_state = 0;
                vt->dirty = 1;
            }
            else if (c == '7') { vt->saved_cx = vt->cx; vt->saved_cy = vt->cy; vt->esc_state = 0; }
            else if (c == '8') { vt->cx = vt->saved_cx; vt->cy = vt->saved_cy; vt->wrap_pending = 0; vt_clamp_cursor(vt); vt->esc_state = 0; }
            else { vt->esc_state = 0; }
            continue;
        } else if (vt->esc_state == 2) {
            if (c >= 0x40 && c <= 0x7E) {
                vt->csi_buf[vt->csi_len] = '\0';
                vt_handle_csi(vt, pty_fd, (char)c, now_ms);
                vt->esc_state = 0;
            } else if (vt->csi_len < (int)sizeof(vt->csi_buf) - 1) {
                vt->csi_buf[vt->csi_len++] = (char)c;
            }
            continue;
        } else if (vt->esc_state == 3) {
            if (c == '\007') {
                vt_handle_osc(vt, pty_fd);
                vt->esc_state = 0;
            } else if (c == 0x1B) {
                vt->esc_state = 5;
            } else if (vt->osc_len < (int)sizeof(vt->osc_buf) - 1) {
                vt->osc_buf[vt->osc_len++] = (char)c;
            }
            continue;
        } else if (vt->esc_state == 5) {
            if (c == '\\') vt_handle_osc(vt, pty_fd);
            vt->esc_state = 0;
            continue;
        } else if (vt->esc_state == 4) {
            vt->esc_state = 0;
            continue;
        }

        if (vt->u8_rem > 0) {
            if ((c & 0xC0) == 0x80) {
                vt->u8_cp = (vt->u8_cp << 6) | (uint32_t)(c & 0x3F);
                vt->u8_rem--;
                if (vt->u8_rem == 0) {
                    uint32_t cp = vt->u8_cp;
                    if (cp < vt->u8_min_cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
                        cp = 0xFFFD;
                    }
                    vt_put_cp(vt, cp);
                }
                continue;
            } else {
                vt->u8_rem = 0;
            }
        }

        if (c == 0x1B) { vt->esc_state = 1; continue; }
        if (c == '\r') { vt->cx = 0; vt->wrap_pending = 0; vt->dirty = 1; continue; }
        if (c == '\n') { vt_newline(vt); vt->dirty = 1; continue; }
        if (c == '\b' || c == 0x7F) {
            vt->wrap_pending = 0;
            if (vt->cx > 0) vt->cx--;
            vt->dirty = 1;
            continue;
        }
        if (c == '\t') {
            vt->wrap_pending = 0;
            vt->cx = (vt->cx + 8) & ~7;
            if (vt->cx >= vt->cols) vt->cx = vt->cols - 1;
            vt->dirty = 1;
            continue;
        }
        if (c < 32) continue;

        if (c < 0x80) {
            vt_put_cp(vt, (uint32_t)c);
        } else if ((c & 0xE0) == 0xC0) {
            vt->u8_cp = c & 0x1F; vt->u8_min_cp = 0x80; vt->u8_rem = 1;
        } else if ((c & 0xF0) == 0xE0) {
            vt->u8_cp = c & 0x0F; vt->u8_min_cp = 0x800; vt->u8_rem = 2;
        } else if ((c & 0xF8) == 0xF0) {
            vt->u8_cp = c & 0x07; vt->u8_min_cp = 0x10000; vt->u8_rem = 3;
        }
    }
}

int vt_check_sync_timeout(vt_state_t *vt, int64_t now_ms) {
    if (vt->sync_update && now_ms - vt->sync_start_ms >= TERM_SYNC_TIMEOUT_MS) {
        vt->sync_update = 0;
        vt->sync_start_ms = 0;
        vt->dirty = 1;
        return 1;
    }
    return 0;
}

void vt_render(fb_state_t *fb, const layout_t *l, vt_state_t *vt) {
    fill_rect(fb, 0, l->bar_h + 2, l->fb_w, l->kbd_y0 - (l->bar_h + 2), COL_DEF_BG);
    for (int r = 0; r < vt->rows; r++) {
        int py = l->term_y0 + r * l->cell_h;
        for (int c = 0; c < vt->cols; c++) {
            vt_cell_t cell = vt->cells[r][c];
            if (cell.width == 0) continue;
            int is_cur = vt->cursor_visible &&
                         (r == vt->cy && (c == vt->cx || (cell.width == 2 && c + 1 == vt->cx)));
            uint32_t fg = is_cur ? COL_DEF_BG : cell.fg;
            uint32_t bg = is_cur ? COL_CURSOR_BG : cell.bg;
            draw_glyph(fb, l->term_x0 + c * l->cell_w, py, cell.cp ? cell.cp : ' ',
                       l->term_scale, fg, bg, 1, cell.width);
        }
    }
    vt->dirty = 0;
}
