/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Copyright (c) 2026 Karoid
 *
 * libcamx_shim.c - Lightweight Bionic LD_PRELOAD shim for on-demand CamX bridge.
 * 1. Emulates Android system properties (__system_property_*) in-process and loads
 *    /vendor/build.prop + /vendor/default.prop so hwservicemanager, QTI gralloc
 *    allocator, and camera.qcom.so work without Android init / property_service.
 * 2. Fast-fails unavailable Android framework HIDL services (e.g. ISensorManager).
 * 3. Routes __android_log_* to stdout when CAMX_DEBUG is set.
 */
typedef unsigned char uint8_t;
typedef unsigned int uint32_t;
typedef unsigned long size_t;

extern int vprintf(const char *fmt, __builtin_va_list ap);
extern int printf(const char *fmt, ...);
extern int fflush(void *stream);
extern char *getenv(const char *name);
extern int strcmp(const char *a, const char *b);
extern size_t strlen(const char *s);
extern void *memcpy(void *d, const void *s, size_t n);
extern int open(const char *path, int flags, ...);
extern long read(int fd, void *buf, size_t n);
extern int close(int fd);
extern void *dlsym(void *handle, const char *symbol);

#define RTLD_NEXT ((void *)-1)

#define O_RDONLY 0
#define MAX_PROPS 1024
#define MAX_KEY   96
#define MAX_VAL   128

struct fake_prop {
    char key[MAX_KEY];
    char val[MAX_VAL];
    uint32_t serial;
};

static struct fake_prop g_props[MAX_PROPS];
static int g_prop_count = 0;
static int g_inited = 0;
static int g_lock = 0;
static int g_debug = -1;

static void lock_acquire(void) {
    while (__atomic_test_and_set(&g_lock, __ATOMIC_ACQUIRE)) { }
}
static void lock_release(void) {
    __atomic_clear(&g_lock, __ATOMIC_RELEASE);
}

static int debug_level(void) {
    if (g_debug < 0) {
        const char *e = getenv("CAMX_DEBUG");
        if (!e || !e[0] || e[0] == '0') g_debug = 0;
        else if (e[0] == '2') g_debug = 2;
        else g_debug = 1;
    }
    return g_debug;
}

static void prop_put(const char *k, const char *v) {
    if (!k || !k[0]) return;
    if (!v) v = "";
    for (int i = 0; i < g_prop_count; i++) {
        if (strcmp(g_props[i].key, k) == 0) {
            size_t vl = strlen(v);
            if (vl >= MAX_VAL) vl = MAX_VAL - 1;
            memcpy(g_props[i].val, v, vl);
            g_props[i].val[vl] = '\0';
            g_props[i].serial += 2;
            return;
        }
    }
    if (g_prop_count >= MAX_PROPS) return;
    struct fake_prop *p = &g_props[g_prop_count++];
    size_t kl = strlen(k);
    if (kl >= MAX_KEY) kl = MAX_KEY - 1;
    memcpy(p->key, k, kl);
    p->key[kl] = '\0';
    size_t vl = strlen(v);
    if (vl >= MAX_VAL) vl = MAX_VAL - 1;
    memcpy(p->val, v, vl);
    p->val[vl] = '\0';
    p->serial = 2;
}

static void load_prop_file(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    static char buf[65536];
    long n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    char *p = buf;
    while (*p) {
        char *line = p;
        while (*p && *p != '\n' && *p != '\r') p++;
        if (*p) { *p = '\0'; p++; }
        while (*p == '\n' || *p == '\r') p++;
        if (line[0] == '\0' || line[0] == '#') continue;
        char *eq = line;
        while (*eq && *eq != '=') eq++;
        if (*eq != '=') continue;
        *eq = '\0';
        prop_put(line, eq + 1);
    }
}

__attribute__((constructor))
static void ensure_init(void) {
    if (__atomic_load_n(&g_inited, __ATOMIC_ACQUIRE)) return;
    lock_acquire();
    if (!__atomic_load_n(&g_inited, __ATOMIC_RELAXED)) {
        load_prop_file("/vendor/default.prop");
        load_prop_file("/vendor/build.prop");
        prop_put("hwservicemanager.ready", "true");
        prop_put("ro.property_service.version", "2");
        prop_put("ro.board.platform", "lito");
        prop_put("ro.hardware", "qcom");
        prop_put("ro.hardware.gralloc", "lito");
        prop_put("ro.boot.hardware", "qcom");
        prop_put("ro.build.version.sdk", "34");
        prop_put("ro.product.model", "SM-M236L");
        prop_put("ro.product.device", "m23xq");
        prop_put("ro.product.manufacturer", "samsung");
        __atomic_store_n(&g_inited, 1, __ATOMIC_RELEASE);
    }
    lock_release();
}

static struct fake_prop *prop_lookup_locked(const char *name) {
    if (!name) return 0;
    for (int i = 0; i < g_prop_count; i++) {
        if (strcmp(g_props[i].key, name) == 0) {
            return &g_props[i];
        }
    }
    return 0;
}

static struct fake_prop *prop_lookup(const char *name) {
    ensure_init();
    if (!name) return 0;
    lock_acquire();
    struct fake_prop *found = prop_lookup_locked(name);
    lock_release();
    return found;
}

int __system_property_set(const char *key, const char *value) {
    ensure_init();
    if (!key) return -1;
    lock_acquire();
    prop_put(key, value);
    lock_release();
    return 0;
}

int __system_property_get(const char *name, char *value) {
    ensure_init();
    if (!name) {
        if (value) value[0] = '\0';
        return 0;
    }
    lock_acquire();
    struct fake_prop *p = prop_lookup_locked(name);
    if (!p) {
        lock_release();
        if (value) value[0] = '\0';
        return 0;
    }
    size_t vl = strlen(p->val);
    if (vl >= 92) vl = 91; /* PROP_VALUE_MAX - 1 */
    if (value) {
        memcpy(value, p->val, vl);
        value[vl] = '\0';
    }
    lock_release();
    return (int)vl;
}

const void *__system_property_find(const char *name) {
    return (const void *)prop_lookup(name);
}

int __system_property_read(const void *pi, char *name, char *value) {
    if (!pi) {
        if (value) value[0] = '\0';
        return 0;
    }
    lock_acquire();
    const struct fake_prop *p = (const struct fake_prop *)pi;
    if (name) {
        size_t kl = strlen(p->key);
        if (kl >= 32) kl = 31; /* Android PROP_NAME_MAX - 1 */
        memcpy(name, p->key, kl);
        name[kl] = '\0';
    }
    size_t vl = strlen(p->val);
    if (vl >= 92) vl = 91;
    if (value) {
        memcpy(value, p->val, vl);
        value[vl] = '\0';
    }
    lock_release();
    return (int)vl;
}

void __system_property_read_callback(
        const void *pi,
        void (*callback)(void *cookie, const char *name, const char *value, uint32_t serial),
        void *cookie) {
    if (!pi || !callback) return;
    char kbuf[MAX_KEY];
    char vbuf[MAX_VAL];
    uint32_t ser;
    lock_acquire();
    const struct fake_prop *p = (const struct fake_prop *)pi;
    size_t kl = strlen(p->key);
    if (kl >= MAX_KEY) kl = MAX_KEY - 1;
    memcpy(kbuf, p->key, kl);
    kbuf[kl] = '\0';
    size_t vl = strlen(p->val);
    if (vl >= MAX_VAL) vl = MAX_VAL - 1;
    memcpy(vbuf, p->val, vl);
    vbuf[vl] = '\0';
    ser = p->serial;
    lock_release();
    callback(cookie, kbuf, vbuf, ser);
}

uint32_t __system_property_serial(const void *pi) {
    if (!pi) return 0;
    lock_acquire();
    uint32_t ser = ((const struct fake_prop *)pi)->serial;
    lock_release();
    return ser;
}

uint32_t __system_property_area_serial(void) {
    ensure_init();
    lock_acquire();
    uint32_t s = (uint32_t)(g_prop_count + 1);
    lock_release();
    return s;
}

int __system_property_wait(const void *pi, uint32_t old_serial,
                           uint32_t *new_serial_ptr, const void *relative_timeout) {
    (void)old_serial;
    (void)relative_timeout;
    ensure_init();
    lock_acquire();
    uint32_t s = pi ? ((const struct fake_prop *)pi)->serial : (uint32_t)(g_prop_count + 2);
    lock_release();
    if (new_serial_ptr) *new_serial_ptr = s + 1;
    return 1;
}

static char prio_char(int prio) {
    if (prio <= 3) return 'D';
    if (prio == 4) return 'I';
    if (prio == 5) return 'W';
    if (prio == 6) return 'E';
    return 'F';
}

int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    int dl = debug_level();
    if ((dl >= 2 && prio >= 4) || (dl >= 1 && prio >= 5)) {
        printf("[%c/%s] ", prio_char(prio), tag ? tag : "?");
        __builtin_va_list ap;
        __builtin_va_start(ap, fmt);
        vprintf(fmt, ap);
        __builtin_va_end(ap);
        printf("\n");
        fflush(0);
    }
    return 0;
}

int __android_log_vprint(int prio, const char *tag, const char *fmt, __builtin_va_list ap) {
    int dl = debug_level();
    if ((dl >= 2 && prio >= 4) || (dl >= 1 && prio >= 5)) {
        printf("[%c/%s] ", prio_char(prio), tag ? tag : "?");
        vprintf(fmt, ap);
        printf("\n");
        fflush(0);
    }
    return 0;
}

int __android_log_write(int prio, const char *tag, const char *text) {
    int dl = debug_level();
    if ((dl >= 2 && prio >= 4) || (dl >= 1 && prio >= 5)) {
        printf("[%c/%s] %s\n", prio_char(prio), tag ? tag : "?", text ? text : "");
        fflush(0);
    }
    return 0;
}

/*
 * Fast-fail missing Android framework HIDL services (e.g. ISensorManager, IPerf,
 * IDisplayConfig) by clearing retry=false in getRawServiceInternal while allowing
 * allocator/mapper/IServiceManager normally.
 */
static int str_contains(const char *hay, const char *needle) {
    if (!hay || !needle) return 0;
    size_t nlen = strlen(needle);
    if (nlen == 0) return 1;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && p[i] == needle[i]) i++;
        if (i == nlen) return 1;
    }
    return 0;
}

static void *g_real_get_raw_svc = 0;

void *__camx_hidl_helper(const uint8_t *desc_str, uint8_t *retry_ptr) {
    void *fn = __atomic_load_n(&g_real_get_raw_svc, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = dlsym(
            RTLD_NEXT,
            "_ZN7android8hardware7details21getRawServiceInternalERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEESA_bb");
        __atomic_store_n(&g_real_get_raw_svc, fn, __ATOMIC_RELEASE);
    }
    if (desc_str && retry_ptr && *retry_ptr) {
        /* libc++ 64-bit std::string (LSB of byte 0 == 1 means long string, ptr at +16) */
        const char *s = (desc_str[0] & 1)
            ? *(const char * const *)(desc_str + 16)
            : (const char *)(desc_str + 1);
        if (s && !str_contains(s, "allocator") && !str_contains(s, "mapper") &&
            !str_contains(s, "IServiceManager")) {
            *retry_ptr = 0;
        }
    }
    return fn;
}

__asm__(
    ".globl _ZN7android8hardware7details21getRawServiceInternalERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEESA_bb\n"
    ".type _ZN7android8hardware7details21getRawServiceInternalERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEESA_bb, @function\n"
    "_ZN7android8hardware7details21getRawServiceInternalERKNSt3__112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEESA_bb:\n"
    "  stp x29, x30, [sp, #-64]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  str x8, [sp, #48]\n"
    "  add x1, sp, #32\n"
    "  bl __camx_hidl_helper\n"
    "  mov x16, x0\n"
    "  ldr x8, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #64\n"
    "  cbz x16, 1f\n"
    "  br x16\n"
    "1:\n"
    "  str xzr, [x8]\n"
    "  ret\n"
);
