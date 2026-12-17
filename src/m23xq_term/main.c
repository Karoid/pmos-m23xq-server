/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2026 Karoid
 *
 * main.c - CLI entrypoint, PTY session lifecycle (default /bin/login,
 *          opt-in validated --autologin <user>, immediate respawn on shell
 *          exit even if background jobs hold the PTY), and main poll() loop.
 */
#define _GNU_SOURCE
#include "m23xq_term.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) { (void)s; g_quit = 1; }

void send_pty(int pty_fd, const char *s, size_t n) {
    if (pty_fd >= 0 && n > 0) {
        if (write(pty_fd, s, n) < 0) {}
    }
}

static int resolve_autologin_user(const char *u, char *home_out, size_t home_sz) {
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
    if (home_out && home_sz > 0) {
        const char *dir = (pw->pw_dir && pw->pw_dir[0]) ? pw->pw_dir : "/";
        snprintf(home_out, home_sz, "%s", dir);
    }
    return 1;
}

static int spawn_shell(const layout_t *l, const char *autologin_user, pid_t *out_pid) {
    struct winsize ws = {
        .ws_row = (unsigned short)l->term_rows,
        .ws_col = (unsigned short)l->term_cols,
        .ws_xpixel = 0,
        .ws_ypixel = 0
    };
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

        char home_dir[256] = "/";
        if (autologin_user && autologin_user[0] &&
            resolve_autologin_user(autologin_user, home_dir, sizeof(home_dir))) {
            setenv("HOME", home_dir, 1);
            if (chdir(home_dir) != 0) { if (chdir("/") != 0) {} }
            execl("/bin/su", "su", "-", "--", autologin_user, (char *)NULL);
            _exit(127);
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

static void reset_kbd_session_state(kbd_state_t *kbd) {
    ime_commit(kbd);
    kbd->shift = 0;
    kbd->sym = 0;
    kbd->kor = 0;
    kbd->ctrl = 0;
    kbd->hw_shift = 0;
    kbd->hw_ctrl = 0;
    kbd->pressed_key = -1;
    kbd->full_redraw = 1;
    kbd->dirty = 1;
}

static int respawn_session(const layout_t *l, vt_state_t *vt, kbd_state_t *kbd,
                           char *autologin_user, int *pty_fd, pid_t *sh_pid,
                           int64_t *last_spawn_ms, int *rapid_fail_cnt) {
    /* Drain any buffered output from the dying session before closing master */
    if (*pty_fd >= 0) {
        char drain[1024];
        for (int tries = 0; tries < 8; tries++) {
            ssize_t n = read(*pty_fd, drain, sizeof(drain));
            if (n <= 0) break;
        }
        close(*pty_fd);
        *pty_fd = -1;
    }

    pid_t reaped;
    while ((reaped = waitpid(-1, NULL, WNOHANG)) > 0) {
        if (reaped == *sh_pid) *sh_pid = -1;
    }

    reset_kbd_session_state(kbd);
    if (g_quit) return -1;

    int64_t now = mono_ms();
    if (*last_spawn_ms > 0 && now - *last_spawn_ms < 1000LL) {
        (*rapid_fail_cnt)++;
        if (autologin_user[0] != '\0' && *rapid_fail_cnt >= 3) {
            fprintf(stderr, "m23xq-term: autologin failed %d times rapidly; falling back to /bin/login\n",
                    *rapid_fail_cnt);
            autologin_user[0] = '\0';
        }
    } else {
        *rapid_fail_cnt = 0;
    }

    int backoff_ms = 200;
    if (*rapid_fail_cnt == 2) backoff_ms = 500;
    else if (*rapid_fail_cnt == 3) backoff_ms = 1000;
    else if (*rapid_fail_cnt >= 4) backoff_ms = 2000;
    usleep((useconds_t)backoff_ms * 1000U);

    if (g_quit) return -1;

    vt_reset(vt);
    *last_spawn_ms = mono_ms();
    *pty_fd = spawn_shell(l, autologin_user, sh_pid);
    return (*pty_fd >= 0) ? 0 : -1;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [OPTIONS]\n"
        "  --autologin <user>           Opt-in console auto-login for an existing non-root user\n"
        "                               (default: spawn /bin/login)\n"
        "  --inet-probe                 Enable non-blocking 15s TCP probe (1.1.1.1:443 / 8.8.8.8:53)\n"
        "  --no-inet-probe              Disable external TCP probe (default; shows LAN/OFF via wlan0)\n"
        "  --font <path>                Path to M23U GNU Unifont BMP table\n"
        "                               (default: %s)\n"
        "  --render-ppm <in> <out.ppm>  Offline PTY-to-PPM renderer for visual QA\n"
        "  -h, --help                   Show this help message\n",
        prog, UNIFONT_DEFAULT_PATH);
}

static int run_render_ppm(const char *font_path, int inet_probe,
                          const char *render_in, const char *render_out) {
    int rc = 1;
    fb_state_t fb;
    vt_state_t *vt = NULL;
    status_state_t st;
    kbd_state_t kbd;
    FILE *rf = NULL;
    FILE *pf = NULL;
    uint8_t *row = NULL;

    memset(&fb, 0, sizeof(fb));
    memset(&kbd, 0, sizeof(kbd));
    status_init(&st, inet_probe);

    fb.drm_fd = -1;
    fb.uni_map = MAP_FAILED;
    fb.width = 1080;
    fb.height = 2408;
    fb.pitch = fb.width * 4;
    fb.fb_size = (uint64_t)fb.pitch * fb.height;
    fb.fb = calloc(1, fb.fb_size);
    fb.back = fb.fb;
    fb.fb_owned_malloc = 1;
    if (!fb.fb) goto cleanup;

    unifont_init(&fb, font_path);

    layout_t layout;
    layout_compute(&layout, (int)fb.width, (int)fb.height);

    vt = calloc(1, sizeof(*vt));
    if (!vt) goto cleanup;

    vt_init(vt, layout.term_cols, layout.term_rows);
    /* Use privacy-safe placeholder status text in offline QA renders */
    snprintf(st.ip_text, sizeof(st.ip_text), "192.0.2.1");
    snprintf(st.time_text, sizeof(st.time_text), "12:00");
    snprintf(st.bat_text, sizeof(st.bat_text), "85%%");
    st.bat_pct = 85;
    st.inet_ok = inet_probe ? 1 : 0;
    kbd_init_layout(&kbd, &layout);

    rf = fopen(render_in, "rb");
    if (!rf) {
        perror(render_in);
        rc = 2;
        goto cleanup;
    }
    char rbuf[4096];
    size_t rn;
    int64_t now = mono_ms();
    while ((rn = fread(rbuf, 1, sizeof(rbuf), rf)) > 0) {
        vt_feed(vt, -1, rbuf, rn, now);
    }
    fclose(rf);
    rf = NULL;

    status_render(&fb, &layout, &st);
    vt_render(&fb, &layout, vt);
    kbd_render(&fb, &layout, &kbd, NULL, NULL);

    int pfd = open(render_out, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (pfd < 0) {
        perror(render_out);
        rc = 3;
        goto cleanup;
    }
    pf = fdopen(pfd, "wb");
    if (!pf) {
        close(pfd);
        rc = 3;
        goto cleanup;
    }

    size_t row_bytes = (size_t)fb.width * 3;
    row = malloc(row_bytes);
    if (!row) goto cleanup;

    if (fprintf(pf, "P6\n%u %u\n255\n", fb.width, fb.height) < 0) {
        rc = 3;
        goto cleanup;
    }
    for (uint32_t y = 0; y < fb.height; y++) {
        for (uint32_t x = 0; x < fb.width; x++) {
            uint32_t px = fb.fb[(size_t)y * fb.width + x];
            row[x * 3 + 0] = (uint8_t)((px >> 16) & 0xFF);
            row[x * 3 + 1] = (uint8_t)((px >> 8) & 0xFF);
            row[x * 3 + 2] = (uint8_t)(px & 0xFF);
        }
        if (fwrite(row, 1, row_bytes, pf) != row_bytes) {
            rc = 3;
            goto cleanup;
        }
    }
    if (fclose(pf) != 0) {
        pf = NULL;
        rc = 3;
        goto cleanup;
    }
    pf = NULL;
    rc = 0;

cleanup:
    free(row);
    if (pf) fclose(pf);
    if (rf) fclose(rf);
    free(vt);
    status_cleanup(&st);
    unifont_cleanup(&fb);
    drm_cleanup(&fb);
    return rc;
}

#define MAX_MT_SLOTS 10
typedef struct {
    int x;
    int y;
    int active;
    int down_pending;
} mt_slot_t;

int main(int argc, char **argv) {
    const char *font_path = UNIFONT_DEFAULT_PATH;
    const char *autologin_arg = NULL;
    const char *render_in = NULL;
    const char *render_out = NULL;
    int inet_probe = 0; /* Privacy-first default: local wlan0 IPv4 only unless opted in */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--autologin") == 0 && i + 1 < argc) {
            autologin_arg = argv[++i];
        } else if (strcmp(argv[i], "--inet-probe") == 0) {
            inet_probe = 1;
        } else if (strcmp(argv[i], "--no-inet-probe") == 0) {
            inet_probe = 0;
        } else if (strcmp(argv[i], "--font") == 0 && i + 1 < argc) {
            font_path = argv[++i];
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
        return run_render_ppm(font_path, inet_probe, render_in, render_out);
    }

    char autologin_user[33] = "";
    if (autologin_arg && autologin_arg[0]) {
        if (!resolve_autologin_user(autologin_arg, NULL, 0)) {
            fprintf(stderr, "ERROR: Invalid --autologin user '%s' (must be an existing non-root user)\n",
                    autologin_arg);
            return 2;
        }
        snprintf(autologin_user, sizeof(autologin_user), "%s", autologin_arg);
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    fb_state_t fb;
    if (drm_init(&fb) != 0) return 1;
    unifont_init(&fb, font_path);

    layout_t layout;
    layout_compute(&layout, (int)fb.width, (int)fb.height);

    vt_state_t *vt = calloc(1, sizeof(*vt));
    if (!vt) {
        unifont_cleanup(&fb);
        drm_cleanup(&fb);
        return 1;
    }
    vt_init(vt, layout.term_cols, layout.term_rows);

    status_state_t st;
    status_init(&st, inet_probe);
    status_refresh_local(&st);

    kbd_state_t kbd;
    memset(&kbd, 0, sizeof(kbd));
    kbd_init_layout(&kbd, &layout);

    status_render(&fb, &layout, &st);
    vt_render(&fb, &layout, vt);
    kbd_render(&fb, &layout, &kbd, NULL, NULL);
    drm_flush(&fb);
    st.dirty = 0;

    pid_t sh_pid = -1;
    int64_t last_spawn_ms = mono_ms();
    int rapid_fail_cnt = 0;
    int pty_fd = spawn_shell(&layout, autologin_user, &sh_pid);
    if (pty_fd < 0) {
        free(vt);
        status_cleanup(&st);
        unifont_cleanup(&fb);
        drm_cleanup(&fb);
        return 2;
    }

    kbd_open_inputs(&kbd);

    mt_slot_t mt_slots[MAX_MT_SLOTS];
    memset(mt_slots, 0, sizeof(mt_slots));
    int cur_slot = 0;
    int64_t last_kbd_scan_ms = mono_ms();

    while (!g_quit) {
        if (!fb.screen_on && st.probe_fd >= 0) {
            status_cleanup(&st);
        }

        struct pollfd pfds[10];
        int nfds = 0;
        int idx_pty = nfds;
        pfds[nfds++] = (struct pollfd){ .fd = pty_fd, .events = POLLIN };

        int idx_ts  = -1;
        if (kbd.ts_fd >= 0)  { idx_ts  = nfds; pfds[nfds++] = (struct pollfd){ .fd = kbd.ts_fd,  .events = POLLIN }; }
        int idx_pwr = -1;
        if (kbd.pwr_fd >= 0) { idx_pwr = nfds; pfds[nfds++] = (struct pollfd){ .fd = kbd.pwr_fd, .events = POLLIN }; }
        int idx_vol = -1;
        if (kbd.vol_fd >= 0) { idx_vol = nfds; pfds[nfds++] = (struct pollfd){ .fd = kbd.vol_fd, .events = POLLIN }; }

        int idx_kbd[MAX_HW_KBDS];
        for (int i = 0; i < MAX_HW_KBDS; i++) idx_kbd[i] = -1;
        for (int i = 0; i < kbd.n_kbds; i++) {
            idx_kbd[i] = nfds;
            pfds[nfds++] = (struct pollfd){ .fd = kbd.kbd_fds[i], .events = POLLIN };
        }

        int idx_probe = -1;
        if (st.probe_fd >= 0) {
            idx_probe = nfds;
            pfds[nfds++] = (struct pollfd){ .fd = st.probe_fd, .events = POLLOUT };
        }

        int timeout_ms = 1000;
        if (kbd.pressed_key >= 0 || vt->sync_update || st.probe_fd >= 0) timeout_ms = 100;

        int pr = poll(pfds, (nfds_t)nfds, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        int64_t now_ms = mono_ms();

        if (pr == 0 && kbd.pressed_key >= 0) {
            kbd.pressed_key = -1;
            kbd.dirty = 1;
        }

        if (idx_probe >= 0 && (pfds[idx_probe].revents & (POLLOUT | POLLERR | POLLHUP | POLLNVAL))) {
            status_probe_on_writable(&st, now_ms);
        }

        int need_respawn = 0;
        if (pfds[idx_pty].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            char buf[8192];
            ssize_t n = read(pty_fd, buf, sizeof(buf));
            if (n > 0) {
                vt_feed(vt, pty_fd, buf, (size_t)n, now_ms);
            } else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                need_respawn = 1;
            }
        }

        if (idx_ts >= 0 && (pfds[idx_ts].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            close(kbd.ts_fd);
            kbd.ts_fd = -1;
        } else if (idx_ts >= 0 && (pfds[idx_ts].revents & POLLIN)) {
            struct input_event ev;
            ssize_t r;
            while ((r = read(kbd.ts_fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_SLOT) {
                        if (ev.value >= 0 && ev.value < MAX_MT_SLOTS) cur_slot = ev.value;
                    } else if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) {
                        mt_slots[cur_slot].x = ev.value;
                    } else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) {
                        mt_slots[cur_slot].y = ev.value;
                    } else if (ev.code == ABS_MT_TRACKING_ID) {
                        if (ev.value >= 0) {
                            mt_slots[cur_slot].active = 1;
                            mt_slots[cur_slot].down_pending = fb.screen_on ? 1 : 0;
                        } else {
                            mt_slots[cur_slot].active = 0;
                            mt_slots[cur_slot].down_pending = 0;
                            if (kbd.pressed_key >= 0) {
                                kbd.pressed_key = -1;
                                kbd.dirty = 1;
                            }
                        }
                    }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    if (ev.value == 1 && !mt_slots[cur_slot].active) {
                        mt_slots[cur_slot].active = 1;
                        mt_slots[cur_slot].down_pending = fb.screen_on ? 1 : 0;
                    } else if (ev.value == 0) {
                        for (int s = 0; s < MAX_MT_SLOTS; s++) {
                            mt_slots[s].active = 0;
                            mt_slots[s].down_pending = 0;
                        }
                        if (kbd.pressed_key >= 0) {
                            kbd.pressed_key = -1;
                            kbd.dirty = 1;
                        }
                    }
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    for (int s = 0; s < MAX_MT_SLOTS; s++) {
                        if (mt_slots[s].down_pending) {
                            mt_slots[s].down_pending = 0;
                            if (fb.screen_on) {
                                kbd_handle_touch_tap(&kbd, &fb, &layout,
                                                     mt_slots[s].x, mt_slots[s].y,
                                                     pty_fd, vt->app_cursor);
                            }
                        }
                    }
                }
            }
            if (r < 0 && errno != EAGAIN && errno != EINTR) {
                close(kbd.ts_fd);
                kbd.ts_fd = -1;
            }
        }

        if (idx_pwr >= 0 && (pfds[idx_pwr].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            close(kbd.pwr_fd);
            kbd.pwr_fd = -1;
        } else if (idx_pwr >= 0 && (pfds[idx_pwr].revents & POLLIN)) {
            struct input_event ev;
            ssize_t r;
            while ((r = read(kbd.pwr_fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY) kbd_handle_hw_key(&kbd, &fb, ev.code, ev.value, pty_fd, vt->app_cursor);
            }
            if (r < 0 && errno != EAGAIN && errno != EINTR) {
                close(kbd.pwr_fd);
                kbd.pwr_fd = -1;
            }
        }

        if (idx_vol >= 0 && (pfds[idx_vol].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            close(kbd.vol_fd);
            kbd.vol_fd = -1;
        } else if (idx_vol >= 0 && (pfds[idx_vol].revents & POLLIN)) {
            struct input_event ev;
            ssize_t r;
            while ((r = read(kbd.vol_fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY) kbd_handle_hw_key(&kbd, &fb, ev.code, ev.value, pty_fd, vt->app_cursor);
            }
            if (r < 0 && errno != EAGAIN && errno != EINTR) {
                close(kbd.vol_fd);
                kbd.vol_fd = -1;
            }
        }

        for (int i = 0; i < kbd.n_kbds; ) {
            if (idx_kbd[i] >= 0 && (pfds[idx_kbd[i]].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                kbd_drop_hw_keyboard(&kbd, i);
                for (int j = i; j < kbd.n_kbds; j++) idx_kbd[j] = idx_kbd[j + 1];
                continue;
            }
            if (idx_kbd[i] >= 0 && (pfds[idx_kbd[i]].revents & POLLIN)) {
                struct input_event ev;
                ssize_t r;
                int dropped = 0;
                while ((r = read(kbd.kbd_fds[i], &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
                    if (ev.type == EV_KEY) {
                        kbd_handle_hw_key(&kbd, &fb, ev.code, ev.value, pty_fd, vt->app_cursor);
                    }
                }
                if (r < 0 && errno != EAGAIN && errno != EINTR) {
                    kbd_drop_hw_keyboard(&kbd, i);
                    for (int j = i; j < kbd.n_kbds; j++) idx_kbd[j] = idx_kbd[j + 1];
                    dropped = 1;
                }
                if (dropped) continue;
            }
            i++;
        }

        pid_t reaped;
        while ((reaped = waitpid(-1, NULL, WNOHANG)) > 0) {
            if (reaped == sh_pid) {
                sh_pid = -1;
                need_respawn = 1;
            }
        }

        if (need_respawn) {
            if (respawn_session(&layout, vt, &kbd, autologin_user, &pty_fd, &sh_pid,
                                &last_spawn_ms, &rapid_fail_cnt) != 0) {
                break;
            }
            for (int s = 0; s < MAX_MT_SLOTS; s++) mt_slots[s].down_pending = 0;
        }

        if (now_ms - last_kbd_scan_ms >= 3000LL) {
            last_kbd_scan_ms = now_ms;
            kbd_rescan_hw_keyboards(&kbd);
        }

        vt_check_sync_timeout(vt, now_ms);
        if (fb.screen_on) {
            status_tick(&st, now_ms);
        } else if (st.probe_fd >= 0) {
            status_cleanup(&st);
        }

        if (fb.screen_on && !vt->sync_update && (vt->dirty || kbd.dirty || st.dirty)) {
            int fy0 = layout.fb_h, fy1 = 0;
            if (st.dirty) {
                status_render(&fb, &layout, &st);
                st.dirty = 0;
                if (0 < fy0) fy0 = 0;
                if (layout.bar_h + 2 > fy1) fy1 = layout.bar_h + 2;
            }
            if (vt->dirty) {
                vt_render(&fb, &layout, vt);
                if (layout.bar_h + 2 < fy0) fy0 = layout.bar_h + 2;
                if (layout.kbd_y0 > fy1) fy1 = layout.kbd_y0;
            }
            if (kbd.dirty) {
                int ky0 = layout.fb_h, ky1 = 0;
                kbd_render(&fb, &layout, &kbd, &ky0, &ky1);
                if (ky0 < fy0) fy0 = ky0;
                if (ky1 > fy1) fy1 = ky1;
            }
            if (fy1 > fy0) {
                drm_flush_band(&fb, fy0, fy1);
            }
        }
    }

    kbd_close_inputs(&kbd);
    status_cleanup(&st);
    if (pty_fd >= 0) close(pty_fd);
    if (sh_pid > 0) {
        kill(sh_pid, SIGHUP);
        waitpid(sh_pid, NULL, WNOHANG);
    }
    free(vt);
    unifont_cleanup(&fb);
    drm_cleanup(&fb);
    return 0;
}
