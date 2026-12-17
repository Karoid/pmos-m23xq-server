/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * drm_fb.c - DRM/KMS dumb framebuffer, dynamic layout, strict UTF-8 decoder,
 *            and magic-validated GNU Unifont BMP glyph renderer.
 */
#define _GNU_SOURCE
#include "m23xq_term.h"
#include "../font8x16.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int64_t mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
    }
    return (int64_t)time(NULL) * 1000LL;
}

static void write_sysfs(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (write(fd, val, strlen(val)) < 0) {}
        close(fd);
    }
}

void set_backlight(int level) {
    char buf[32];
    if (level < 0) level = 0;
    if (level > 255) level = 255;
    snprintf(buf, sizeof(buf), "%d", level);
    write_sysfs("/sys/class/backlight/panel0-backlight/brightness", buf);
    write_sysfs("/sys/class/backlight/panel/brightness", buf);
}

void layout_compute(layout_t *l, int fb_w, int fb_h) {
    memset(l, 0, sizeof(*l));
    if (fb_w < 320) fb_w = 320;
    if (fb_h < 480) fb_h = 480;
    l->fb_w = fb_w;
    l->fb_h = fb_h;

    if (fb_w == 1080 && fb_h == 2408) {
        /* Exact notch & rounded-corner safe geometry for SM-M236L (m23xq) */
        l->bar_h            = 102;
        l->bar_left_x       = 58;
        l->bar_right_margin = 64;
        l->bar_text_y       = 38;
        l->bar_scale        = 2;
        l->off_w            = 124;
        l->off_h            = 60;
        l->off_x            = fb_w - l->bar_right_margin - l->off_w; /* 892 */
        l->off_y            = 26;
        l->term_x0          = 12;
        l->term_y0          = 112;
        l->term_scale       = 2;
        l->cell_w           = 8 * l->term_scale;
        l->cell_h           = 16 * l->term_scale;
        l->kbd_y0           = 1548;
        l->kbd_bottom_pad   = 42;
        l->term_cols        = 66;
        l->term_rows        = 43;
        return;
    }

    /* Proportional layout for other portrait/landscape panels */
    l->bar_scale        = (fb_w >= 800) ? 2 : 1;
    l->bar_h            = (fb_h * 45) / 1000;
    if (l->bar_h < 32 * l->bar_scale) l->bar_h = 32 * l->bar_scale;
    if (l->bar_h > 128) l->bar_h = 128;
    l->bar_left_x       = (fb_w * 5) / 100;
    l->bar_right_margin = (fb_w * 5) / 100;
    l->bar_text_y       = (l->bar_h - 16 * l->bar_scale) / 2;
    if (l->bar_text_y < 4) l->bar_text_y = 4;
    l->off_w            = 62 * l->bar_scale;
    l->off_h            = (l->bar_h * 60) / 100;
    if (l->off_h < 22 * l->bar_scale) l->off_h = 22 * l->bar_scale;
    l->off_x            = fb_w - l->bar_right_margin - l->off_w;
    l->off_y            = (l->bar_h - l->off_h) / 2;

    l->term_scale       = (fb_w >= 800) ? 2 : 1;
    l->cell_w           = 8 * l->term_scale;
    l->cell_h           = 16 * l->term_scale;
    l->term_x0          = 12;
    l->term_y0          = l->bar_h + 10;
    l->kbd_y0           = (fb_h * 64) / 100;
    if (l->kbd_y0 < l->term_y0 + l->cell_h * 6) l->kbd_y0 = l->term_y0 + l->cell_h * 6;
    l->kbd_bottom_pad   = (fb_h * 18) / 1000;
    if (l->kbd_bottom_pad < 8) l->kbd_bottom_pad = 8;

    int cols = (fb_w - 2 * l->term_x0) / l->cell_w;
    int rows = (l->kbd_y0 - l->term_y0 - 8) / l->cell_h;
    if (cols < 20) cols = 20;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    if (rows < 6) rows = 6;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    l->term_cols = cols;
    l->term_rows = rows;
}

void drm_flush_band(fb_state_t *fb, int y0, int y1) {
    if (fb->drm_fd < 0 || !fb->fb_id || !fb->screen_on) return;
    if (fb->fb && fb->back && fb->back != fb->fb) {
        if (y0 < 0) y0 = 0;
        if (y1 > (int)fb->height) y1 = (int)fb->height;
        if (y1 > y0) {
            size_t off = (size_t)y0 * (size_t)fb->pitch;
            size_t len = (size_t)(y1 - y0) * (size_t)fb->pitch;
            if (off + len <= (size_t)fb->fb_size) {
                memcpy((uint8_t *)fb->fb + off, (const uint8_t *)fb->back + off, len);
            }
        }
    }
    struct drm_mode_fb_dirty_cmd dirty;
    memset(&dirty, 0, sizeof(dirty));
    dirty.fb_id = fb->fb_id;
    ioctl(fb->drm_fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

void drm_flush(fb_state_t *fb) {
    drm_flush_band(fb, 0, (int)fb->height);
}

int drm_set_power(fb_state_t *fb, int on) {
    if (fb->drm_fd < 0) return -1;
    struct drm_mode_crtc crtc;
    memset(&crtc, 0, sizeof(crtc));
    crtc.crtc_id = fb->crtc_id;
    if (on) {
        crtc.fb_id = fb->fb_id;
        crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&fb->conn_id;
        crtc.count_connectors = 1;
        crtc.mode = fb->mode;
        crtc.mode_valid = 1;
        if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) {
            perror("DRM_IOCTL_MODE_SETCRTC(on)");
            return -1;
        }
        fb->screen_on = 1;
        set_backlight(fb->brightness);
        drm_flush(fb);
        /* Samsung SDE splash-disable callback zeroes backlight ~170ms after first SETCRTC */
        usleep(350000);
        set_backlight(fb->brightness);
        drm_flush(fb);
    } else {
        set_backlight(0);
        crtc.fb_id = 0;
        crtc.count_connectors = 0;
        crtc.mode_valid = 0;
        ioctl(fb->drm_fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
        fb->screen_on = 0;
    }
    return 0;
}

int drm_init(fb_state_t *fb) {
    memset(fb, 0, sizeof(*fb));
    fb->drm_fd = -1;
    fb->uni_map = MAP_FAILED;
    fb->brightness = 180;

    fb->drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
    if (fb->drm_fd < 0) {
        perror("open /dev/dri/card0");
        return -1;
    }
    ioctl(fb->drm_fd, DRM_IOCTL_SET_MASTER, 0);

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof(res));
    if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        perror("DRM_IOCTL_MODE_GETRESOURCES");
        drm_cleanup(fb);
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
    if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        drm_cleanup(fb);
        return -1;
    }
    uint32_t n_conns = res.count_connectors > 32 ? 32 : res.count_connectors;
    uint32_t n_crtcs = res.count_crtcs > 32 ? 32 : res.count_crtcs;

    for (uint32_t i = 0; i < n_conns; i++) {
        struct drm_mode_get_connector conn;
        memset(&conn, 0, sizeof(conn));
        conn.connector_id = conns[i];
        if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;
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
        if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;
        uint32_t n_modes  = conn.count_modes > 16 ? 16 : conn.count_modes;
        uint32_t n_c_encs = conn.count_encoders > 16 ? 16 : conn.count_encoders;
        if (n_modes == 0) continue;

        fb->conn_id = conn.connector_id;
        fb->mode = modes[0];
        for (uint32_t m = 0; m < n_modes; m++) {
            if (strstr(modes[m].name, "x60x") != NULL) {
                fb->mode = modes[m];
                break;
            }
        }
        fb->width  = fb->mode.hdisplay;
        fb->height = fb->mode.vdisplay;

        uint32_t enc_id = conn.encoder_id ? conn.encoder_id : (n_c_encs ? c_encs[0] : 0);
        if (enc_id) {
            struct drm_mode_get_encoder enc;
            memset(&enc, 0, sizeof(enc));
            enc.encoder_id = enc_id;
            if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0) {
                if (enc.crtc_id) {
                    fb->crtc_id = enc.crtc_id;
                } else {
                    for (uint32_t c = 0; c < n_crtcs && c < 32; c++) {
                        if (enc.possible_crtcs & (1U << c)) {
                            fb->crtc_id = crtcs[c];
                            break;
                        }
                    }
                }
            }
        }
        if (!fb->crtc_id && n_crtcs > 0) fb->crtc_id = crtcs[0];
        break;
    }

    if (!fb->conn_id || !fb->crtc_id || fb->width == 0 || fb->height == 0) {
        fprintf(stderr, "No connected DRM display found\n");
        drm_cleanup(fb);
        return -1;
    }

    struct drm_mode_create_dumb creq;
    memset(&creq, 0, sizeof(creq));
    creq.width  = fb->width;
    creq.height = fb->height;
    creq.bpp    = 32;
    if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        perror("DRM_IOCTL_MODE_CREATE_DUMB");
        drm_cleanup(fb);
        return -1;
    }
    fb->handle  = creq.handle;
    fb->pitch   = creq.pitch;
    fb->fb_size = creq.size;
    if ((uint64_t)fb->pitch < (uint64_t)fb->width * 4U || (fb->pitch & 3U) != 0 ||
        fb->fb_size == 0 || fb->fb_size < (uint64_t)fb->pitch * fb->height) {
        fprintf(stderr, "Invalid DRM dumb buffer geometry (pitch=%u size=%llu for %ux%u)\n",
                fb->pitch, (unsigned long long)fb->fb_size, fb->width, fb->height);
        drm_cleanup(fb);
        return -1;
    }

    struct drm_mode_fb_cmd fbcmd;
    memset(&fbcmd, 0, sizeof(fbcmd));
    fbcmd.width  = fb->width;
    fbcmd.height = fb->height;
    fbcmd.pitch  = fb->pitch;
    fbcmd.bpp    = 32;
    fbcmd.depth  = 24;
    fbcmd.handle = fb->handle;
    if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_ADDFB, &fbcmd) < 0) {
        perror("DRM_IOCTL_MODE_ADDFB");
        drm_cleanup(fb);
        return -1;
    }
    fb->fb_id = fbcmd.fb_id;

    struct drm_mode_map_dumb mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.handle = fb->handle;
    if (ioctl(fb->drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        perror("DRM_IOCTL_MODE_MAP_DUMB");
        drm_cleanup(fb);
        return -1;
    }
    fb->fb = mmap(NULL, fb->fb_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                  fb->drm_fd, (off_t)mreq.offset);
    if (fb->fb == MAP_FAILED) {
        perror("mmap dumb fb");
        fb->fb = NULL;
        drm_cleanup(fb);
        return -1;
    }
    memset(fb->fb, 0, fb->fb_size);
    fb->back = calloc(1, (size_t)fb->fb_size);
    if (!fb->back) {
        perror("calloc shadow backbuffer");
        drm_cleanup(fb);
        return -1;
    }
    if (drm_set_power(fb, 1) != 0) {
        drm_cleanup(fb);
        return -1;
    }
    return 0;
}

void drm_cleanup(fb_state_t *fb) {
    if (fb->drm_fd >= 0 && fb->screen_on) {
        drm_set_power(fb, 0);
    }
    if (fb->back && fb->back != fb->fb) {
        free(fb->back);
    }
    fb->back = NULL;
    if (fb->fb) {
        if (fb->fb_owned_malloc) {
            free(fb->fb);
        } else {
            munmap(fb->fb, fb->fb_size);
        }
        fb->fb = NULL;
    }
    if (fb->drm_fd >= 0) {
        if (fb->fb_id) {
            ioctl(fb->drm_fd, DRM_IOCTL_MODE_RMFB, &fb->fb_id);
            fb->fb_id = 0;
        }
        if (fb->handle) {
            struct drm_mode_destroy_dumb dreq;
            memset(&dreq, 0, sizeof(dreq));
            dreq.handle = fb->handle;
            ioctl(fb->drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
            fb->handle = 0;
        }
        close(fb->drm_fd);
        fb->drm_fd = -1;
    }
}

void unifont_init(fb_state_t *fb, const char *path) {
    fb->uni_map = MAP_FAILED;
    fb->uni_widths = NULL;
    fb->uni_glyphs = NULL;
    if (!path || !path[0]) return;

    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;

    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_size == (off_t)M23U_FILE_SIZE) {
        void *map = mmap(NULL, M23U_FILE_SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map != MAP_FAILED) {
            const uint8_t *hdr = (const uint8_t *)map;
            if (memcmp(hdr, M23U_MAGIC, 4) == 0 && hdr[4] == M23U_VERSION) {
                fb->uni_map    = map;
                fb->uni_widths = hdr + M23U_HEADER_SIZE;
                fb->uni_glyphs = fb->uni_widths + 65536;
            } else {
                fprintf(stderr, "m23xq-term: ignoring %s (invalid M23U header)\n", path);
                munmap(map, M23U_FILE_SIZE);
            }
        }
    } else {
        fprintf(stderr, "m23xq-term: ignoring %s (expected %u-byte regular M23U file)\n",
                path, (unsigned)M23U_FILE_SIZE);
    }
    close(fd);
}

void unifont_cleanup(fb_state_t *fb) {
    if (fb->uni_map != MAP_FAILED) {
        munmap(fb->uni_map, M23U_FILE_SIZE);
        fb->uni_map = MAP_FAILED;
        fb->uni_widths = NULL;
        fb->uni_glyphs = NULL;
    }
}

int cp_cell_width(uint32_t cp) {
    /* Zero-width combining marks, format controls, Hangul medial/trailing Jamo, VS */
    if (cp == 0 || cp == 0x00AD) return 0;
    if (cp >= 0x0300 && cp <= 0x036F) return 0;
    if (cp >= 0x0483 && cp <= 0x0489) return 0;
    if (cp >= 0x0591 && cp <= 0x05BD) return 0;
    if (cp >= 0x0610 && cp <= 0x061A) return 0;
    if (cp >= 0x064B && cp <= 0x065F) return 0;
    if (cp >= 0x1160 && cp <= 0x11FF) return 0;
    if (cp >= 0x1AB0 && cp <= 0x1AFF) return 0;
    if (cp >= 0x1DC0 && cp <= 0x1DFF) return 0;
    if (cp >= 0x200B && cp <= 0x200F) return 0;
    if (cp >= 0x202A && cp <= 0x202E) return 0;
    if (cp >= 0x2060 && cp <= 0x206F) return 0;
    if (cp >= 0x20D0 && cp <= 0x20FF) return 0;
    if (cp >= 0xD7B0 && cp <= 0xD7FF) return 0;
    if (cp >= 0xFE00 && cp <= 0xFE0F) return 0;
    if (cp >= 0xFE20 && cp <= 0xFE2F) return 0;
    if (cp == 0xFEFF) return 0;
    if (cp >= 0xE0100 && cp <= 0xE01EF) return 0;

    /* Wide: CJK, Hangul Choseong & Syllables, Fullwidth, Emoji presentations */
    if (cp >= 0x1100 && cp <= 0x115F) return 2;
    if (cp == 0x231A || cp == 0x231B || (cp >= 0x23E9 && cp <= 0x23EC) || cp == 0x23F0 || cp == 0x23F3) return 2;
    if (cp == 0x25FD || cp == 0x25FE || cp == 0x2614 || cp == 0x2615) return 2;
    if ((cp >= 0x2648 && cp <= 0x2653) || cp == 0x267F || cp == 0x2693 || cp == 0x26A1) return 2;
    if (cp == 0x26AA || cp == 0x26AB || cp == 0x26BD || cp == 0x26BE || cp == 0x26C4 || cp == 0x26C5) return 2;
    if (cp == 0x26CE || cp == 0x26D4 || cp == 0x26EA || cp == 0x26F2 || cp == 0x26F3 || cp == 0x26F5 || cp == 0x26FA || cp == 0x26FD) return 2;
    if (cp == 0x2705 || cp == 0x270A || cp == 0x270B || cp == 0x2728 || cp == 0x274C || cp == 0x274E) return 2;
    if ((cp >= 0x2753 && cp <= 0x2755) || cp == 0x2757 || (cp >= 0x2795 && cp <= 0x2797) || cp == 0x27B0 || cp == 0x27BF) return 2;
    if (cp == 0x2B1B || cp == 0x2B1C || cp == 0x2B50 || cp == 0x2B55) return 2;
    if (cp >= 0x2E80 && cp <= 0x303E) return 2;
    if (cp >= 0x3041 && cp <= 0x33FF) return 2;
    if (cp >= 0x3400 && cp <= 0x4DBF) return 2;
    if (cp >= 0x4E00 && cp <= 0xA4CF) return 2;
    if (cp >= 0xA960 && cp <= 0xA97C) return 2;
    if (cp >= 0xAC00 && cp <= 0xD7A3) return 2;
    if (cp >= 0xF900 && cp <= 0xFAFF) return 2;
    if (cp >= 0xFE10 && cp <= 0xFE19) return 2;
    if (cp >= 0xFE30 && cp <= 0xFE6F) return 2;
    if (cp >= 0xFF00 && cp <= 0xFF60) return 2;
    if (cp >= 0xFFE0 && cp <= 0xFFE6) return 2;
    if (cp >= 0x1F000 && cp <= 0x1FAFF) return 2;
    if (cp >= 0x20000 && cp <= 0x3FFFD) return 2;
    return 1;
}

int is_wide_cp(uint32_t cp) {
    return cp_cell_width(cp) == 2;
}

uint32_t utf8_decode_one(const unsigned char **pp) {
    const unsigned char *p = *pp;
    unsigned char b0 = p[0];
    if (b0 == 0) return 0;
    if (b0 < 0x80) {
        *pp = p + 1;
        return b0;
    }
    if ((b0 & 0xE0) == 0xC0) {
        unsigned char b1 = p[1];
        if ((b1 & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(b1 & 0x3F);
            if (cp >= 0x80) {
                *pp = p + 2;
                return cp;
            }
        }
    } else if ((b0 & 0xF0) == 0xE0) {
        unsigned char b1 = p[1];
        if ((b1 & 0xC0) == 0x80) {
            unsigned char b2 = p[2];
            if ((b2 & 0xC0) == 0x80) {
                uint32_t cp = ((uint32_t)(b0 & 0x0F) << 12) |
                              ((uint32_t)(b1 & 0x3F) << 6) |
                              (uint32_t)(b2 & 0x3F);
                if (cp >= 0x800 && (cp < 0xD800 || cp > 0xDFFF)) {
                    *pp = p + 3;
                    return cp;
                }
            }
        }
    } else if ((b0 & 0xF8) == 0xF0) {
        unsigned char b1 = p[1];
        if ((b1 & 0xC0) == 0x80) {
            unsigned char b2 = p[2];
            if ((b2 & 0xC0) == 0x80) {
                unsigned char b3 = p[3];
                if ((b3 & 0xC0) == 0x80) {
                    uint32_t cp = ((uint32_t)(b0 & 0x07) << 18) |
                                  ((uint32_t)(b1 & 0x3F) << 12) |
                                  ((uint32_t)(b2 & 0x3F) << 6) |
                                  (uint32_t)(b3 & 0x3F);
                    if (cp >= 0x10000 && cp <= 0x10FFFF) {
                        *pp = p + 4;
                        return cp;
                    }
                }
            }
        }
    }
    *pp = p + 1;
    return 0xFFFD;
}

int utf8_display_cols(const char *s) {
    int cols = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = utf8_decode_one(&p);
        cols += cp_cell_width(cp);
    }
    return cols;
}

void fill_rect(fb_state_t *fb, int x, int y, int w, int h, uint32_t col) {
    uint32_t *target = fb->back ? fb->back : fb->fb;
    if (!target || w <= 0 || h <= 0) return;
    if (x >= (int)fb->width || y >= (int)fb->height) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (w <= 0 || h <= 0) return;
    if (w > (int)fb->width - x) w = (int)fb->width - x;
    if (h > (int)fb->height - y) h = (int)fb->height - y;
    if (w <= 0 || h <= 0) return;
    size_t stride = fb->pitch / 4;
    for (int row = y; row < y + h; row++) {
        uint32_t *dst = target + (size_t)row * stride + (size_t)x;
        for (int i = 0; i < w; i++) dst[i] = col;
    }
}

void draw_rect_border(fb_state_t *fb, int x, int y, int w, int h, int t, uint32_t col) {
    fill_rect(fb, x, y, w, t, col);
    fill_rect(fb, x, y + h - t, w, t, col);
    fill_rect(fb, x, y, t, h, col);
    fill_rect(fb, x + w - t, y, t, h, col);
}

uint32_t blend_dim(uint32_t fg, uint32_t bg) {
    uint32_t fr = (fg >> 16) & 0xFF, fg_ = (fg >> 8) & 0xFF, fb = fg & 0xFF;
    uint32_t br = (bg >> 16) & 0xFF, bg_ = (bg >> 8) & 0xFF, bb = bg & 0xFF;
    uint32_t r = (fr * 55 + br * 45) / 100;
    uint32_t g = (fg_ * 55 + bg_ * 45) / 100;
    uint32_t b = (fb * 55 + bb * 45) / 100;
    return 0xFF000000U | (r << 16) | (g << 8) | b;
}

static void draw_ascii_8x16(fb_state_t *fb, int x, int y, uint32_t cp, int scale,
                            uint32_t fg, uint32_t bg, int opaque) {
    const uint8_t *g = font8x16[(cp >= 32 && cp < 127) ? (cp - 32) : ('?' - 32)];
    for (int r = 0; r < 16; r++) {
        uint8_t bits = g[r];
        for (int c = 0; c < 8; c++) {
            int set = (bits & (0x80 >> c)) != 0;
            if (set || opaque) {
                fill_rect(fb, x + c * scale, y + r * scale, scale, scale, set ? fg : bg);
            }
        }
    }
}

void draw_glyph(fb_state_t *fb, int x, int y, uint32_t cp, int scale,
                uint32_t fg, uint32_t bg, int opaque, int target_cols) {
    if (cp >= 32 && cp < 127) {
        draw_ascii_8x16(fb, x, y, cp, scale, fg, bg, opaque);
        return;
    }
    if (fb->uni_widths && cp < 65536) {
        uint8_t uw = fb->uni_widths[cp];
        if (uw == 1 || uw == 2) {
            const uint8_t *g = fb->uni_glyphs + (size_t)cp * 32;
            if (uw == 1) {
                for (int r = 0; r < 16; r++) {
                    uint8_t bits = g[r];
                    for (int c = 0; c < 8; c++) {
                        int set = (bits & (0x80 >> c)) != 0;
                        if (set || opaque) {
                            fill_rect(fb, x + c * scale, y + r * scale, scale, scale, set ? fg : bg);
                        }
                    }
                }
                if (target_cols == 2 && opaque) {
                    fill_rect(fb, x + 8 * scale, y, 8 * scale, 16 * scale, bg);
                }
            } else if (target_cols == 1) {
                /* 16x16 Unifont glyph placed into a narrow 1-cell slot (e.g., U+2714) */
                for (int r = 0; r < 16; r++) {
                    uint16_t bits = (uint16_t)(((uint16_t)g[r * 2] << 8) | g[r * 2 + 1]);
                    for (int c = 0; c < 8; c++) {
                        int set = ((bits & (0xC000 >> (c * 2))) != 0);
                        if (set || opaque) {
                            fill_rect(fb, x + c * scale, y + r * scale, scale, scale, set ? fg : bg);
                        }
                    }
                }
            } else {
                for (int r = 0; r < 16; r++) {
                    uint16_t bits = (uint16_t)(((uint16_t)g[r * 2] << 8) | g[r * 2 + 1]);
                    for (int c = 0; c < 16; c++) {
                        int set = (bits & (0x8000 >> c)) != 0;
                        if (set || opaque) {
                            fill_rect(fb, x + c * scale, y + r * scale, scale, scale, set ? fg : bg);
                        }
                    }
                }
            }
            return;
        }
    }
    draw_ascii_8x16(fb, x, y, '?', scale, fg, bg, opaque);
    if (target_cols == 2 && opaque) {
        fill_rect(fb, x + 8 * scale, y, 8 * scale, 16 * scale, bg);
    }
}

void draw_str_utf8(fb_state_t *fb, int x, int y, const char *s, int scale,
                   uint32_t fg, uint32_t bg, int opaque) {
    int cx = x;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp = utf8_decode_one(&p);
        int w = cp_cell_width(cp);
        if (w == 0) continue;
        draw_glyph(fb, cx, y, cp, scale, fg, bg, opaque, w);
        cx += 8 * scale * w;
    }
}
