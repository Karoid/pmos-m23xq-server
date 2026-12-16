/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Copyright (c) 2026 Karoid
 *
 * camx_bridge.c - Minimal Android 14 Bionic Camera HAL3 (camera.qcom.so) + Gralloc1 bridge
 * Runs on-demand inside an ephemeral read-only /system + /vendor chroot (filesystem view).
 * Zero Zygote, zero background daemon -> 0 MiB idle RAM when not capturing.
 *
 * ABI structure declarations for hw_module_t, hw_device_t, native_handle_t,
 * gralloc1_device_t, camera_module_t, and camera3_* mirror the public Android
 * Open Source Project (AOSP) hardware/libhardware interface definitions
 * (Copyright (C) The Android Open Source Project, licensed under Apache-2.0).
 */
typedef unsigned char uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int uint32_t;
typedef unsigned long uint64_t;
typedef signed int int32_t;
typedef signed long int64_t;
typedef unsigned long size_t;

extern int printf(const char *fmt, ...);
extern int snprintf(char *buf, size_t n, const char *fmt, ...);
extern void *memset(void *s, int c, size_t n);
extern void *memcpy(void *d, const void *s, size_t n);
extern int strcmp(const char *a, const char *b);
extern int atoi(const char *s);
extern int usleep(unsigned int usec);
extern int open(const char *path, int flags, ...);
extern long write(int fd, const void *buf, size_t n);
extern int close(int fd);
extern int ioctl(int fd, unsigned long req, ...);
extern void *malloc(size_t n);
extern void free(void *p);
extern void _exit(int status);
extern void *dlopen(const char *filename, int flags);
extern void *dlsym(void *handle, const char *symbol);
extern char *dlerror(void);
extern int fflush(void *stream);

typedef struct {
    const char *dli_fname;
    void *dli_fbase;
    const char *dli_sname;
    void *dli_saddr;
} Dl_info;
extern int dladdr(const void *addr, Dl_info *info);

typedef struct {
    int si_signo;
    int si_errno;
    int si_code;
    int _pad;
    void *si_addr;
    uint8_t _rest[104];
} siginfo_min_t;

struct sigaction_min {
    int sa_flags;
    int _pad;
    void (*sa_sigaction)(int, siginfo_min_t *, void *);
    uint64_t sa_mask;
    void (*sa_restorer)(void);
};
extern int sigaction(int signum, const struct sigaction_min *act, struct sigaction_min *oldact);

typedef struct {
    size_t index;
    uint32_t tag;
    uint8_t type;
    size_t count;
    union {
        const uint8_t *u8;
        const int32_t *i32;
        const float *f;
        const int64_t *i64;
        const double *d;
    } data;
} camera_metadata_ro_entry_t;
extern int find_camera_metadata_ro_entry(const void *src, uint32_t tag, camera_metadata_ro_entry_t *entry);

static void on_crash(int sig, siginfo_min_t *si, void *uctx) {
    printf("\n*** SIGNAL %d fault_addr=%p ***\n", sig, si ? si->si_addr : 0);
    if (uctx) {
        const uint64_t *u = (const uint64_t *)uctx;
        /* arm64 ucontext: mcontext starts at byte 176 (u[22]); regs[30]=u[53], sp=u[54], pc=u[55] */
        uint64_t pc = u[55], lr = u[53];
        Dl_info di;
        if (dladdr((void *)pc, &di) && di.dli_fname) {
            printf("  PC = 0x%llx (%s + 0x%llx) sym=%s\n",
                   (unsigned long long)pc, di.dli_fname,
                   (unsigned long long)(pc - (uint64_t)di.dli_fbase),
                   di.dli_sname ? di.dli_sname : "?");
        } else {
            printf("  PC = 0x%llx\n", (unsigned long long)pc);
        }
        if (dladdr((void *)lr, &di) && di.dli_fname) {
            printf("  LR = 0x%llx (%s + 0x%llx) sym=%s\n",
                   (unsigned long long)lr, di.dli_fname,
                   (unsigned long long)(lr - (uint64_t)di.dli_fbase),
                   di.dli_sname ? di.dli_sname : "?");
        } else {
            printf("  LR = 0x%llx\n", (unsigned long long)lr);
        }
    }
    fflush(0);
    _exit(128 + sig);
}

#define RTLD_NOW    2
#define RTLD_GLOBAL 0x100
#define O_WRONLY    1
#define O_RDWR      2
#define O_CREAT     0100
#define O_EXCL      0200
#define O_TRUNC     01000
#define O_NOFOLLOW  0100000 /* ARM64 Linux O_NOFOLLOW */

/* Minimal V4L2 output ABI (64-bit Linux) for v4l2loopback streaming */
#define V4L2_BUF_TYPE_VIDEO_OUTPUT 2
#define V4L2_FIELD_NONE            1
#define V4L2_PIX_FMT_YUV420        0x32315559U /* 'YU12' */
#define VIDIOC_S_FMT               0xC0D05605UL

struct v4l2_pix_format_min {
    uint32_t width;
    uint32_t height;
    uint32_t pixelformat;
    uint32_t field;
    uint32_t bytesperline;
    uint32_t sizeimage;
    uint32_t colorspace;
    uint32_t priv;
    uint32_t flags;
    uint32_t ycbcr_enc;
    uint32_t quantization;
    uint32_t xfer_func;
};

struct v4l2_format_min {
    uint32_t type;
    uint32_t _pad;
    union {
        struct v4l2_pix_format_min pix;
        uint8_t raw[200];
    } fmt;
};

typedef struct android_flex_plane {
    uint8_t *top_left;
    int32_t component;      /* 1=Y, 2=Cb(U), 4=Cr(V) */
    int32_t bits_per_component;
    int32_t bits_used;
    int32_t h_increment;
    int32_t v_increment;
    int32_t h_subsampling;
    int32_t v_subsampling;
} android_flex_plane_t;

typedef struct android_flex_layout {
    int32_t format;
    uint32_t num_planes;
    android_flex_plane_t *planes;
} android_flex_layout_t;

static volatile int g_stop_stream = 0;
static void on_stop_sig(int sig, siginfo_min_t *si, void *uctx) {
    (void)sig; (void)si; (void)uctx;
    g_stop_stream = 1;
}

struct Structors {
    void (**preinit_array)(void);
    void (**init_array)(void);
    void (**fini_array)(void);
};
extern void __libc_init(void *raw_args, void (*onexit)(void),
                        int (*slingshot)(int, char **, char **),
                        const struct Structors *structors);
int main(int argc, char **argv);
void _start_main(void *raw_args) {
    static const struct Structors s = {0, 0, 0};
    __libc_init(raw_args, (void (*)(void))0,
                (int (*)(int, char **, char **))main, &s);
}
__asm__(".globl _start\n_start:\n  mov x0, sp\n  b _start_main\n");

/* ===== Android HAL common ABI (64-bit) ===== */
struct hw_module_t;
struct hw_device_t;

struct hw_module_methods_t {
    int (*open)(const struct hw_module_t *module, const char *id,
                struct hw_device_t **device);
};

struct hw_module_t {
    uint32_t tag;
    uint16_t module_api_version;
    uint16_t hal_api_version;
    const char *id;
    const char *name;
    const char *author;
    struct hw_module_methods_t *methods;
    void *dso;
    uint64_t reserved[32 - 7];
};

struct hw_device_t {
    uint32_t tag;
    uint32_t version;
    struct hw_module_t *module;
    uint64_t reserved[12];
    int (*close)(struct hw_device_t *device);
};

typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
} native_handle_t;
typedef const native_handle_t *buffer_handle_t;

/* ===== Gralloc1 ABI ===== */
typedef uint64_t gralloc1_buffer_descriptor_t;
typedef struct gralloc1_rect {
    int32_t left, top, width, height;
} gralloc1_rect_t;

typedef struct gralloc1_device {
    struct hw_device_t common;
    void (*getCapabilities)(struct gralloc1_device *device, uint32_t *outCount, int32_t *outCapabilities);
    void *(*getFunction)(struct gralloc1_device *device, int32_t descriptor);
} gralloc1_device_t;

#define GRALLOC1_FUNCTION_DUMP               1
#define GRALLOC1_FUNCTION_CREATE_DESCRIPTOR  2
#define GRALLOC1_FUNCTION_DESTROY_DESCRIPTOR 3
#define GRALLOC1_FUNCTION_SET_CONSUMER_USAGE 4
#define GRALLOC1_FUNCTION_SET_DIMENSIONS     5
#define GRALLOC1_FUNCTION_SET_FORMAT         6
#define GRALLOC1_FUNCTION_SET_PRODUCER_USAGE 7
#define GRALLOC1_FUNCTION_ALLOCATE           14
#define GRALLOC1_FUNCTION_RETAIN             15
#define GRALLOC1_FUNCTION_RELEASE            16
#define GRALLOC1_FUNCTION_LOCK               18
#define GRALLOC1_FUNCTION_LOCK_FLEX          19
#define GRALLOC1_FUNCTION_UNLOCK             20

typedef int32_t (*PFN_CREATE_DESC)(gralloc1_device_t *, gralloc1_buffer_descriptor_t *);
typedef int32_t (*PFN_DESTROY_DESC)(gralloc1_device_t *, gralloc1_buffer_descriptor_t);
typedef int32_t (*PFN_SET_USAGE)(gralloc1_device_t *, gralloc1_buffer_descriptor_t, uint64_t);
typedef int32_t (*PFN_SET_DIMS)(gralloc1_device_t *, gralloc1_buffer_descriptor_t, uint32_t, uint32_t);
typedef int32_t (*PFN_SET_FORMAT)(gralloc1_device_t *, gralloc1_buffer_descriptor_t, int32_t);
typedef int32_t (*PFN_ALLOCATE)(gralloc1_device_t *, uint32_t, const gralloc1_buffer_descriptor_t *, buffer_handle_t *);
typedef int32_t (*PFN_LOCK)(gralloc1_device_t *, buffer_handle_t, uint64_t, uint64_t, const gralloc1_rect_t *, void **, int32_t);
typedef int32_t (*PFN_LOCK_FLEX)(gralloc1_device_t *, buffer_handle_t, uint64_t, uint64_t, const gralloc1_rect_t *, android_flex_layout_t *, int32_t);
typedef int32_t (*PFN_UNLOCK)(gralloc1_device_t *, buffer_handle_t, int32_t *);
typedef int32_t (*PFN_RELEASE)(gralloc1_device_t *, buffer_handle_t);

#define HAL_PIXEL_FORMAT_BLOB              0x21
#define HAL_PIXEL_FORMAT_YCbCr_420_888     0x23
#define HAL_DATASPACE_UNKNOWN              0
#define HAL_DATASPACE_V0_JFIF              0x08c20000
#define GRALLOC_USAGE_SW_READ_OFTEN        0x00000006ULL
#define GRALLOC_USAGE_HW_CAMERA_WRITE      0x00020000ULL

/* ===== Camera HAL3 ABI ===== */
struct camera3_device;

struct camera_info {
    int facing;
    int orientation;
    uint32_t device_version;
    const void *static_camera_characteristics;
    int resource_cost;
    char **conflicting_devices;
    size_t conflicting_devices_length;
};

struct camera_module_callbacks {
    void (*camera_device_status_change)(const struct camera_module_callbacks *cb,
                                        int camera_id, int new_status);
    void (*torch_mode_status_change)(const struct camera_module_callbacks *cb,
                                     const char *camera_id, int new_status);
};

typedef struct camera_module {
    struct hw_module_t common;
    int (*get_number_of_cameras)(void);
    int (*get_camera_info)(int camera_id, struct camera_info *info);
    int (*set_callbacks)(const struct camera_module_callbacks *callbacks);
    void (*get_vendor_tag_ops)(void *ops);
    int (*open_legacy)(const struct hw_module_t *module, const char *id,
                       uint32_t halVersion, struct hw_device_t **device);
    int (*set_torch_mode)(const char *camera_id, int enabled);
    int (*init)(void);
    int (*get_physical_camera_info)(int physical_camera_id, void **static_metadata);
    int (*is_stream_combination_supported)(int camera_id, const void *streams);
    void (*notify_device_state_change)(uint64_t deviceState);
    void *reserved[5];
} camera_module_t;

typedef struct camera3_stream {
    int stream_type;
    uint32_t width;
    uint32_t height;
    int format;
    uint32_t usage;
    uint32_t max_buffers;
    void *priv;
    int data_space;
    int rotation;
    const char *physical_camera_id;
    void *reserved[24]; /* Samsung Android 14 camera3_stream_t is >= 0x88 bytes */
} camera3_stream_t;

typedef struct camera3_stream_configuration {
    uint32_t num_streams;
    camera3_stream_t **streams;
    uint32_t operation_mode;
    const void *session_parameters;
    void *reserved[8];
} camera3_stream_configuration_t;

typedef struct camera3_stream_buffer {
    camera3_stream_t *stream;
    buffer_handle_t *buffer;
    int status;
    int acquire_fence;
    int release_fence;
} camera3_stream_buffer_t;

typedef struct camera3_capture_request {
    uint32_t frame_number;
    const void *settings;
    camera3_stream_buffer_t *input_buffer;
    uint32_t num_output_buffers;
    const camera3_stream_buffer_t *output_buffers;
    uint32_t num_physcam_settings;
    const char **physcam_id;
    const void **physcam_settings;
    void *reserved[8];
} camera3_capture_request_t;

typedef struct camera3_capture_result {
    uint32_t frame_number;
    const void *result;
    uint32_t num_output_buffers;
    const camera3_stream_buffer_t *output_buffers;
    const camera3_stream_buffer_t *input_buffer;
    uint32_t partial_result;
    uint32_t num_physcam_metadata;
    const char **physcam_ids;
    const void **physcam_metadata;
} camera3_capture_result_t;

typedef struct camera3_notify_msg {
    int type;
    union {
        struct { uint32_t frame_number; int error_code; camera3_stream_t *error_stream; } error;
        struct { uint32_t frame_number; uint64_t timestamp; } shutter;
        uint8_t generic[32];
    } message;
} camera3_notify_msg_t;

typedef struct camera3_callback_ops {
    void (*process_capture_result)(const struct camera3_callback_ops *cb,
                                   const camera3_capture_result_t *result);
    void (*notify)(const struct camera3_callback_ops *cb,
                   const camera3_notify_msg_t *msg);
} camera3_callback_ops_t;

typedef struct camera3_device_ops {
    int (*initialize)(const struct camera3_device *dev, const camera3_callback_ops_t *cb);
    int (*configure_streams)(const struct camera3_device *dev, camera3_stream_configuration_t *stream_list);
    int (*register_stream_buffers)(const struct camera3_device *dev, const void *buf_set);
    const void *(*construct_default_request_settings)(const struct camera3_device *dev, int type);
    int (*process_capture_request)(const struct camera3_device *dev, camera3_capture_request_t *request);
    void (*get_metadata_vendor_tag_ops)(const struct camera3_device *dev, void *ops);
    void (*dump)(const struct camera3_device *dev, int fd);
    int (*flush)(const struct camera3_device *dev);
    void *reserved[8];
} camera3_device_ops_t;

typedef struct camera3_device {
    struct hw_device_t common;
    camera3_device_ops_t *ops;
    void *priv;
} camera3_device_t;

#define CAMERA3_STREAM_OUTPUT          0
#define CAMERA3_TEMPLATE_PREVIEW       1
#define CAMERA3_TEMPLATE_STILL_CAPTURE 2
#define CAMERA3_JPEG_BLOB_ID           0x00FF

typedef struct camera3_jpeg_blob {
    uint16_t jpeg_blob_id;
    uint32_t jpeg_size;
} camera3_jpeg_blob_t;

#define NUM_PREV_BUFS 6
static int g_jpeg_done = 0;
static int g_preview_done = 0;
static int g_stream_mode = 0;
static int g_prev_free[NUM_PREV_BUFS];
static int g_prev_ready[NUM_PREV_BUFS];
static buffer_handle_t g_prev_bufs[NUM_PREV_BUFS];
static camera3_stream_t *g_jpeg_stream_ptr = 0;
static camera3_stream_t *g_prev_stream_ptr = 0;

static void on_cam_status(const struct camera_module_callbacks *cb, int id, int st) {
    (void)cb; (void)id; (void)st;
}
static void on_torch_status(const struct camera_module_callbacks *cb, const char *id, int st) {
    (void)cb; (void)id; (void)st;
}

static void on_capture_result(const camera3_callback_ops_t *cb,
                              const camera3_capture_result_t *res) {
    (void)cb;
    for (uint32_t i = 0; i < res->num_output_buffers; i++) {
        const camera3_stream_buffer_t *sb = &res->output_buffers[i];
        if (!g_stream_mode) {
            printf("[result] frame=%u stream=%s status=%d rel_fence=%d\n",
                   res->frame_number,
                   sb->stream == g_jpeg_stream_ptr ? "JPEG" : "PREV",
                   sb->status, sb->release_fence);
            fflush(0);
        }
        if (sb->release_fence >= 0) close(sb->release_fence);
        if (sb->stream == g_jpeg_stream_ptr) {
            __atomic_store_n(&g_jpeg_done, (sb->status == 0) ? 1 : -1, __ATOMIC_RELEASE);
        } else if (sb->stream == g_prev_stream_ptr) {
            if (sb->buffer) {
                for (int k = 0; k < NUM_PREV_BUFS; k++) {
                    if (*sb->buffer == g_prev_bufs[k]) {
                        if (g_stream_mode && sb->status == 0) {
                            __atomic_store_n(&g_prev_ready[k], 1, __ATOMIC_RELEASE);
                        } else {
                            __atomic_store_n(&g_prev_free[k], 1, __ATOMIC_RELEASE);
                        }
                        break;
                    }
                }
            }
            if (sb->status == 0) __atomic_fetch_add(&g_preview_done, 1, __ATOMIC_ACQ_REL);
        }
    }
}

static void on_notify(const camera3_callback_ops_t *cb, const camera3_notify_msg_t *msg) {
    (void)cb;
    if (g_stream_mode) return;
    if (msg->type == 2) {
        printf("[notify] SHUTTER frame=%u ts=%llu\n",
               msg->message.shutter.frame_number,
               (unsigned long long)msg->message.shutter.timestamp);
    } else if (msg->type == 1) {
        printf("[notify] ERROR frame=%u code=%d\n",
               msg->message.error.frame_number, msg->message.error.error_code);
    }
    fflush(0);
}

static int g1_alloc(gralloc1_device_t *g1, uint32_t w, uint32_t h, int32_t fmt,
                    uint64_t prod_usage, uint64_t cons_usage, buffer_handle_t *out_buf) {
    PFN_CREATE_DESC  fn_create  = (PFN_CREATE_DESC)g1->getFunction(g1, GRALLOC1_FUNCTION_CREATE_DESCRIPTOR);
    PFN_DESTROY_DESC fn_destroy = (PFN_DESTROY_DESC)g1->getFunction(g1, GRALLOC1_FUNCTION_DESTROY_DESCRIPTOR);
    PFN_SET_DIMS     fn_dims    = (PFN_SET_DIMS)g1->getFunction(g1, GRALLOC1_FUNCTION_SET_DIMENSIONS);
    PFN_SET_FORMAT   fn_fmt     = (PFN_SET_FORMAT)g1->getFunction(g1, GRALLOC1_FUNCTION_SET_FORMAT);
    PFN_SET_USAGE    fn_prod    = (PFN_SET_USAGE)g1->getFunction(g1, GRALLOC1_FUNCTION_SET_PRODUCER_USAGE);
    PFN_SET_USAGE    fn_cons    = (PFN_SET_USAGE)g1->getFunction(g1, GRALLOC1_FUNCTION_SET_CONSUMER_USAGE);
    PFN_ALLOCATE     fn_alloc   = (PFN_ALLOCATE)g1->getFunction(g1, GRALLOC1_FUNCTION_ALLOCATE);
    if (!fn_create || !fn_dims || !fn_fmt || !fn_prod || !fn_cons || !fn_alloc) {
        printf("ERROR: missing gralloc1 function pointers\n");
        return -1;
    }
    gralloc1_buffer_descriptor_t desc = 0;
    int32_t r = fn_create(g1, &desc);
    if (r) { printf("createDesc err=%d\n", r); return r; }
    fn_dims(g1, desc, w, h);
    fn_fmt(g1, desc, fmt);
    fn_prod(g1, desc, prod_usage);
    fn_cons(g1, desc, cons_usage);
    r = fn_alloc(g1, 1, &desc, out_buf);
    if (fn_destroy) fn_destroy(g1, desc);
    if (r) printf("gralloc1 allocate(%ux%u fmt=0x%x) err=%d\n", w, h, fmt, r);
    return r;
}

int main(int argc, char **argv) {
    struct sigaction_min sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = 4; /* SA_SIGINFO */
    sigaction(11, &sa, 0); /* SIGSEGV */
    sigaction(6, &sa, 0);  /* SIGABRT */

    if (argc >= 2 && strcmp(argv[1], "--test-gralloc") == 0) {
        printf("Testing gralloc.lito.so...\n"); fflush(0);
        void *gh = dlopen("/vendor/lib64/hw/gralloc.lito.so", RTLD_NOW | RTLD_GLOBAL);
        if (!gh) { printf("dlopen err: %s\n", dlerror()); fflush(0); _exit(3); }
        struct hw_module_t *gmod = (struct hw_module_t *)dlsym(gh, "HMI");
        printf("gmod=%p id=%s api=0x%x methods=%p open=%p\n",
               (void*)gmod, gmod && gmod->id ? gmod->id : "?",
               gmod ? gmod->module_api_version : 0,
               gmod ? (void*)gmod->methods : 0,
               (gmod && gmod->methods) ? (void*)gmod->methods->open : 0);
        fflush(0);
        if (!gmod || !gmod->methods || !gmod->methods->open) {
            printf("ERROR: gralloc HMI invalid\n"); fflush(0); _exit(4);
        }
        gralloc1_device_t *g1 = 0;
        int rc = gmod->methods->open(gmod, "gralloc", (struct hw_device_t **)&g1);
        printf("open(gralloc) rc=%d g1=%p\n", rc, (void*)g1); fflush(0);
        if (rc != 0 || !g1) {
            rc = gmod->methods->open(gmod, "gpu0", (struct hw_device_t **)&g1);
            printf("open(gpu0) rc=%d g1=%p\n", rc, (void*)g1); fflush(0);
        }
        if (rc == 0 && g1) {
            buffer_handle_t b = 0;
            int ar = g1_alloc(g1, 640, 480, HAL_PIXEL_FORMAT_YCbCr_420_888,
                              GRALLOC_USAGE_HW_CAMERA_WRITE, GRALLOC_USAGE_SW_READ_OFTEN, &b);
            printf("g1_alloc(640x480 YUV) rc=%d handle=%p fds=%d ints=%d fd0=%d\n",
                   ar, (void*)b, b ? b->numFds : -1, b ? b->numInts : -1,
                   (b && b->numFds > 0) ? b->data[0] : -1);
            fflush(0);
            if (ar == 0 && b) {
                PFN_RELEASE fn_rel = (PFN_RELEASE)g1->getFunction(g1, GRALLOC1_FUNCTION_RELEASE);
                if (fn_rel) fn_rel(g1, b);
            }
        }
        _exit(0);
    }

    const char *hal_path = "/vendor/lib64/hw/camera.qcom.so";
    printf("camx_bridge: loading %s...\n", hal_path);
    fflush(0);

    void *h = dlopen(hal_path, RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        printf("ERROR: dlopen(%s) failed: %s\n", hal_path, dlerror());
        _exit(1);
    }
    camera_module_t *cam_mod = (camera_module_t *)dlsym(h, "HMI");
    if (!cam_mod) {
        printf("ERROR: dlsym(HMI) failed: %s\n", dlerror());
        _exit(2);
    }
    printf("Loaded HMI: id=%s name=%s api=0x%x\n",
           cam_mod->common.id ? cam_mod->common.id : "?",
           cam_mod->common.name ? cam_mod->common.name : "?",
           cam_mod->common.module_api_version);
    fflush(0);

    if (cam_mod->init) {
        int r = cam_mod->init();
        printf("cam_mod->init() = %d\n", r);
        fflush(0);
    }

    static const struct camera_module_callbacks mcb = { on_cam_status, on_torch_status };
    if (cam_mod->set_callbacks) {
        cam_mod->set_callbacks(&mcb);
    }

    int num_cams = cam_mod->get_number_of_cameras ? cam_mod->get_number_of_cameras() : 0;
    printf("Detected cameras: %d\n", num_cams);
    for (int i = 0; i < num_cams; i++) {
        struct camera_info info;
        memset(&info, 0, sizeof(info));
        int rc = cam_mod->get_camera_info(i, &info);
        printf("  cam[%d]: rc=%d facing=%s(%d) orientation=%d version=0x%x\n",
               i, rc, info.facing == 0 ? "BACK" : (info.facing == 1 ? "FRONT" : "EXT"),
               info.facing, info.orientation, info.device_version);
    }
    fflush(0);

    int is_capture = (argc >= 2 && strcmp(argv[1], "--capture") == 0);
    int is_stream  = (argc >= 2 && strcmp(argv[1], "--stream") == 0);
    if (!is_capture && !is_stream) {
        _exit(0);
    }

    int cam_id = (argc >= 3) ? atoi(argv[2]) : 0;
    const char *out_path = (argc >= 4) ? argv[3] : (is_stream ? "/dev/video20" : "/run-bin/capture.jpg");
    int w_in = (argc >= 5) ? atoi(argv[4]) : (is_stream ? 640 : 1920);
    int h_in = (argc >= 6) ? atoi(argv[5]) : (is_stream ? 480 : 1080);
    int mf_in = (is_stream && argc >= 7) ? atoi(argv[6]) : 0;
    if (cam_id < 0 || cam_id >= num_cams) {
        printf("ERROR: invalid camera id %d (available: 0..%d)\n", cam_id, num_cams - 1);
        _exit(2);
    }
    if (w_in < 16 || w_in > 8192 || h_in < 16 || h_in > 8192 || mf_in < 0) {
        printf("ERROR: invalid dimensions/frame limit (%dx%d max_frames=%d)\n", w_in, h_in, mf_in);
        _exit(2);
    }
    if (is_stream && ((w_in & 1) != 0 || (h_in & 1) != 0)) {
        printf("ERROR: --stream requires even YUV420 dimensions (%dx%d)\n", w_in, h_in);
        _exit(2);
    }
    uint32_t width = (uint32_t)w_in;
    uint32_t height = (uint32_t)h_in;
    uint32_t max_frames = (uint32_t)mf_in;

    if (is_stream) {
        g_stream_mode = 1;
        struct sigaction_min sstop;
        memset(&sstop, 0, sizeof(sstop));
        sstop.sa_sigaction = on_stop_sig;
        sstop.sa_flags = 4;
        sigaction(2, &sstop, 0);  /* SIGINT */
        sigaction(15, &sstop, 0); /* SIGTERM */
    }

    /* Query ANDROID_JPEG_MAX_SIZE (0x70006) from static_camera_characteristics */
    uint32_t jpeg_max_size = 8 * 1024 * 1024;
    {
        struct camera_info ci;
        memset(&ci, 0, sizeof(ci));
        if (cam_mod->get_camera_info(cam_id, &ci) == 0 && ci.static_camera_characteristics) {
            camera_metadata_ro_entry_t e;
            memset(&e, 0, sizeof(e));
            if (find_camera_metadata_ro_entry(ci.static_camera_characteristics, 0x70006, &e) == 0 && e.count > 0 && e.data.i32[0] > 0) {
                jpeg_max_size = (uint32_t)e.data.i32[0];
            }
            printf("cam[%d] jpeg_max_size=%u\n", cam_id, jpeg_max_size);
            fflush(0);
        }
    }

    printf("Loading gralloc.lito.so (gralloc1)...\n");
    fflush(0);
    void *gh = dlopen("/vendor/lib64/hw/gralloc.lito.so", RTLD_NOW | RTLD_GLOBAL);
    if (!gh) {
        printf("ERROR: dlopen(gralloc.lito.so) failed: %s\n", dlerror());
        fflush(0);
        _exit(3);
    }
    struct hw_module_t *gmod = (struct hw_module_t *)dlsym(gh, "HMI");
    if (!gmod || !gmod->methods || !gmod->methods->open) {
        printf("ERROR: gralloc HMI invalid\n");
        fflush(0);
        _exit(4);
    }
    gralloc1_device_t *g1 = 0;
    int rc = gmod->methods->open(gmod, "gralloc", (struct hw_device_t **)&g1);
    if (rc != 0 || !g1) {
        rc = gmod->methods->open(gmod, "gpu0", (struct hw_device_t **)&g1);
    }
    if (rc != 0 || !g1) {
        printf("ERROR: gralloc1 open failed: %d\n", rc);
        fflush(0);
        _exit(5);
    }
    printf("gralloc1 opened OK (api=0x%x)\n", gmod->module_api_version);
    fflush(0);

    char id_str[16];
    snprintf(id_str, sizeof(id_str), "%d", cam_id);
    camera3_device_t *cdev = 0;
    rc = cam_mod->common.methods->open(&cam_mod->common, id_str, (struct hw_device_t **)&cdev);
    if (rc != 0 || !cdev) {
        printf("ERROR: camera %d open failed: %d\n", cam_id, rc);
        _exit(6);
    }
    printf("Opened camera %d (version=0x%x)\n", cam_id, cdev->common.version);
    fflush(0);

    static const camera3_callback_ops_t cb_ops = { on_capture_result, on_notify };
    rc = cdev->ops->initialize(cdev, &cb_ops);
    printf("cdev->ops->initialize() = %d\n", rc);
    fflush(0);
    if (rc != 0) {
        _exit(7);
    }

    const void *prev_meta = cdev->ops->construct_default_request_settings(cdev, CAMERA3_TEMPLATE_PREVIEW);
    const void *still_meta = cdev->ops->construct_default_request_settings(cdev, CAMERA3_TEMPLATE_STILL_CAPTURE);
    printf("default settings: prev=%p still=%p\n", prev_meta, still_meta);
    fflush(0);

    camera3_stream_t prev_stream, jpeg_stream;
    camera3_stream_t *streams[2];
    camera3_stream_configuration_t cfg;
    int got_cfg = 0;

    struct {
        const char *label;
        int num;
        uint32_t pw, ph; int pfmt; uint32_t pusage;
        uint32_t jw, jh; int jfmt; uint32_t jusage; int jds;
        const char *phys;
        const void *sp;
    } tries[] = {
        { "640x480 YUV + WxH BLOB (usage=3, phys=NULL, sp=NULL)", 2,
          640, 480, HAL_PIXEL_FORMAT_YCbCr_420_888, 3, width, height, HAL_PIXEL_FORMAT_BLOB, 3, HAL_DATASPACE_V0_JFIF, 0, 0 },
        { "640x480 IMPL + WxH BLOB (usage=3, phys=NULL, sp=NULL)", 2,
          640, 480, 0x22, 3, width, height, HAL_PIXEL_FORMAT_BLOB, 3, HAL_DATASPACE_V0_JFIF, 0, 0 },
        { "1440x1080 YUV + 1440x1080 BLOB (usage=3, phys=NULL, sp=prev)", 2,
          1440, 1080, HAL_PIXEL_FORMAT_YCbCr_420_888, 3, 1440, 1080, HAL_PIXEL_FORMAT_BLOB, 3, HAL_DATASPACE_V0_JFIF, 0, prev_meta },
    };

    if (is_stream) {
        memset(&prev_stream, 0, sizeof(prev_stream));
        prev_stream.stream_type = CAMERA3_STREAM_OUTPUT;
        prev_stream.width = width;
        prev_stream.height = height;
        prev_stream.format = HAL_PIXEL_FORMAT_YCbCr_420_888;
        prev_stream.usage = 3;
        prev_stream.data_space = HAL_DATASPACE_UNKNOWN;
        streams[0] = &prev_stream;
        memset(&cfg, 0, sizeof(cfg));
        cfg.num_streams = 1;
        cfg.streams = streams;
        rc = cdev->ops->configure_streams(cdev, &cfg);
        printf("stream configure_streams(%ux%u YUV) -> rc=%d (u=0x%x max=%u)\n",
               width, height, rc, prev_stream.usage, prev_stream.max_buffers);
        fflush(0);
        if (rc != 0) _exit(8);
        got_cfg = 1;
    } else for (size_t ti = 0; ti < sizeof(tries)/sizeof(tries[0]); ti++) {
        memset(&prev_stream, 0, sizeof(prev_stream));
        memset(&jpeg_stream, 0, sizeof(jpeg_stream));
        prev_stream.stream_type = CAMERA3_STREAM_OUTPUT;
        prev_stream.width = tries[ti].pw;
        prev_stream.height = tries[ti].ph;
        prev_stream.format = tries[ti].pfmt;
        prev_stream.usage = tries[ti].pusage;
        prev_stream.data_space = HAL_DATASPACE_UNKNOWN;
        prev_stream.physical_camera_id = tries[ti].phys;

        streams[0] = &prev_stream;
        if (tries[ti].num == 2) {
            jpeg_stream.stream_type = CAMERA3_STREAM_OUTPUT;
            jpeg_stream.width = tries[ti].jw;
            jpeg_stream.height = tries[ti].jh;
            jpeg_stream.format = tries[ti].jfmt;
            jpeg_stream.usage = tries[ti].jusage;
            jpeg_stream.data_space = tries[ti].jds;
            jpeg_stream.physical_camera_id = tries[ti].phys;
            streams[1] = &jpeg_stream;
            width = tries[ti].jw;
            height = tries[ti].jh;
        }
        memset(&cfg, 0, sizeof(cfg));
        cfg.num_streams = (uint32_t)tries[ti].num;
        cfg.streams = streams;
        cfg.operation_mode = 0;
        cfg.session_parameters = tries[ti].sp;

        printf("Calling configure_streams try[%zu]: prev=(%ux%u fmt=0x%x u=0x%x) jpeg=(%ux%u fmt=0x%x u=0x%x)\n",
               ti, prev_stream.width, prev_stream.height, prev_stream.format, prev_stream.usage,
               jpeg_stream.width, jpeg_stream.height, jpeg_stream.format, jpeg_stream.usage);
        fflush(0);
        rc = cdev->ops->configure_streams(cdev, &cfg);
        printf("try[%zu] %s -> rc=%d (prev_u=0x%x max=%u, jpeg_u=0x%x max=%u)\n",
               ti, tries[ti].label, rc,
               prev_stream.usage, prev_stream.max_buffers,
               jpeg_stream.usage, jpeg_stream.max_buffers);
        fflush(0);
        if (rc == 0) {
            got_cfg = tries[ti].num;
            break;
        }
    }
    if (!got_cfg || (!is_stream && got_cfg != 2)) {
        printf("ERROR: required camera stream configuration failed (got_cfg=%d)\n", got_cfg);
        fflush(0);
        _exit(8);
    }

    g_prev_stream_ptr = &prev_stream;
    g_jpeg_stream_ptr = (got_cfg == 2) ? &jpeg_stream : 0;

    buffer_handle_t jpeg_buf = 0;
    uint32_t jpeg_blob_size = (jpeg_max_size + 4095U) & ~4095U;
    if (jpeg_blob_size < 8 * 1024 * 1024) jpeg_blob_size = 8 * 1024 * 1024;

    for (int k = 0; k < NUM_PREV_BUFS; k++) {
        g_prev_bufs[k] = 0;
        g_prev_free[k] = 1;
        rc = g1_alloc(g1, prev_stream.width, prev_stream.height, prev_stream.format,
                      prev_stream.usage | GRALLOC_USAGE_HW_CAMERA_WRITE,
                      GRALLOC_USAGE_SW_READ_OFTEN, &g_prev_bufs[k]);
        if (rc != 0 || !g_prev_bufs[k]) _exit(9);
    }

    if (got_cfg == 2) {
        rc = g1_alloc(g1, jpeg_blob_size, 1, HAL_PIXEL_FORMAT_BLOB,
                      jpeg_stream.usage | GRALLOC_USAGE_HW_CAMERA_WRITE,
                      GRALLOC_USAGE_SW_READ_OFTEN, &jpeg_buf);
        if (rc != 0 || !jpeg_buf) _exit(10);
    }
    printf("Allocated gralloc1 ION buffers OK (%d prev + 1 jpeg, jpeg_cap=%u)\n",
           NUM_PREV_BUFS, jpeg_blob_size);
    fflush(0);

    if (!prev_meta || !still_meta) {
        printf("ERROR: construct_default_request_settings returned NULL\n");
        fflush(0);
        _exit(11);
    }

    if (is_stream) {
        int vfd = open(out_path, O_RDWR);
        if (vfd < 0) {
            printf("ERROR: open(%s) failed\n", out_path);
            fflush(0);
            _exit(20);
        }
        struct v4l2_format_min vfmt;
        memset(&vfmt, 0, sizeof(vfmt));
        vfmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
        vfmt.fmt.pix.width = width;
        vfmt.fmt.pix.height = height;
        vfmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
        vfmt.fmt.pix.field = V4L2_FIELD_NONE;
        vfmt.fmt.pix.bytesperline = width;
        vfmt.fmt.pix.sizeimage = width * height * 3 / 2;
        vfmt.fmt.pix.colorspace = 1;
        if (ioctl(vfd, VIDIOC_S_FMT, &vfmt) < 0) {
            printf("ERROR: VIDIOC_S_FMT(%s %ux%u YU12) failed\n", out_path, width, height);
            fflush(0);
            close(vfd);
            _exit(21);
        }
        size_t y_size = (size_t)width * height;
        size_t uv_size = y_size / 4;
        size_t frame_bytes = y_size + 2 * uv_size;
        uint8_t *yuv_out = (uint8_t *)malloc(frame_bytes);
        if (!yuv_out) _exit(22);

        PFN_LOCK_FLEX fn_lock_flex = (PFN_LOCK_FLEX)g1->getFunction(g1, GRALLOC1_FUNCTION_LOCK_FLEX);
        PFN_LOCK fn_lock_s = (PFN_LOCK)g1->getFunction(g1, GRALLOC1_FUNCTION_LOCK);
        PFN_UNLOCK fn_unlock_s = (PFN_UNLOCK)g1->getFunction(g1, GRALLOC1_FUNCTION_UNLOCK);
        PFN_RELEASE fn_release_s = (PFN_RELEASE)g1->getFunction(g1, GRALLOC1_FUNCTION_RELEASE);

        printf("STREAMING cam[%d] %ux%u YU12 -> %s (max_frames=%u, Ctrl+C to stop)\n",
               cam_id, width, height, out_path, max_frames);
        fflush(0);

        uint32_t sframe = 0;
        uint32_t written_frames = 0;
        int printed_layout = 0;
        for (int k = 0; k < NUM_PREV_BUFS; k++) g_prev_ready[k] = 0;

        while (!g_stop_stream && (max_frames == 0 || written_frames < max_frames)) {
            /* Submit any free buffers */
            for (int k = 0; k < NUM_PREV_BUFS; k++) {
                if (__atomic_load_n(&g_prev_free[k], __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&g_prev_free[k], 0, __ATOMIC_RELAXED);
                    camera3_stream_buffer_t sb;
                    memset(&sb, 0, sizeof(sb));
                    sb.stream = &prev_stream;
                    sb.buffer = &g_prev_bufs[k];
                    sb.acquire_fence = -1;
                    sb.release_fence = -1;
                    camera3_capture_request_t req;
                    memset(&req, 0, sizeof(req));
                    req.frame_number = sframe++;
                    req.settings = prev_meta;
                    req.num_output_buffers = 1;
                    req.output_buffers = &sb;
                    if (cdev->ops->process_capture_request(cdev, &req) != 0) {
                        __atomic_store_n(&g_prev_free[k], 1, __ATOMIC_RELEASE);
                    }
                }
            }
            /* Drain ready buffers into v4l2loopback */
            int did_work = 0;
            for (int k = 0; k < NUM_PREV_BUFS; k++) {
                if (!__atomic_load_n(&g_prev_ready[k], __ATOMIC_ACQUIRE)) continue;
                __atomic_store_n(&g_prev_ready[k], 0, __ATOMIC_RELAXED);
                did_work = 1;

                gralloc1_rect_t rect = { 0, 0, (int32_t)width, (int32_t)height };
                android_flex_plane_t planes[4];
                android_flex_layout_t lay;
                memset(planes, 0, sizeof(planes));
                memset(&lay, 0, sizeof(lay));
                lay.num_planes = 4;
                lay.planes = planes;

                int packed = 0;
                int flex_locked = (fn_lock_flex && fn_lock_flex(g1, g_prev_bufs[k], 0, GRALLOC_USAGE_SW_READ_OFTEN, &rect, &lay, -1) == 0);
                if (flex_locked) {
                    if (lay.num_planes >= 3) {
                        const android_flex_plane_t *py = 0, *pu = 0, *pv = 0;
                        for (uint32_t pi = 0; pi < lay.num_planes && pi < 4; pi++) {
                            if (lay.planes[pi].component == 1) py = &lay.planes[pi];
                            else if (lay.planes[pi].component == 2) pu = &lay.planes[pi];
                            else if (lay.planes[pi].component == 4) pv = &lay.planes[pi];
                        }
                        if (!py) py = &lay.planes[0];
                        if (!pu) pu = &lay.planes[1];
                        if (!pv) pv = &lay.planes[2];
                        if (!printed_layout) {
                            printed_layout = 1;
                            printf("flex layout: planes=%u Y(h=%d v=%d) U(h=%d v=%d) V(h=%d v=%d)\n",
                                   lay.num_planes,
                                   py->h_increment, py->v_increment,
                                   pu->h_increment, pu->v_increment,
                                   pv->h_increment, pv->v_increment);
                            fflush(0);
                        }
                        if (py->top_left && pu->top_left && pv->top_left &&
                            py->h_increment > 0 && py->v_increment > 0 &&
                            pu->h_increment > 0 && pu->v_increment > 0 &&
                            pv->h_increment > 0 && pv->v_increment > 0) {
                            uint8_t *dy = yuv_out;
                            for (uint32_t row = 0; row < height; row++) {
                                const uint8_t *sy = py->top_left + (int64_t)row * (int64_t)py->v_increment;
                                if (py->h_increment == 1) {
                                    memcpy(dy + (size_t)row * width, sy, width);
                                } else {
                                    for (uint32_t col = 0; col < width; col++)
                                        dy[(size_t)row * width + col] = sy[(int64_t)col * (int64_t)py->h_increment];
                                }
                            }
                            uint8_t *du = yuv_out + y_size;
                            uint8_t *dv = yuv_out + y_size + uv_size;
                            uint32_t hw = width / 2, hh = height / 2;
                            for (uint32_t row = 0; row < hh; row++) {
                                const uint8_t *su = pu->top_left + (int64_t)row * (int64_t)pu->v_increment;
                                const uint8_t *sv = pv->top_left + (int64_t)row * (int64_t)pv->v_increment;
                                for (uint32_t col = 0; col < hw; col++) {
                                    du[(size_t)row * hw + col] = su[(int64_t)col * (int64_t)pu->h_increment];
                                    dv[(size_t)row * hw + col] = sv[(int64_t)col * (int64_t)pv->h_increment];
                                }
                            }
                            packed = 1;
                        }
                    }
                    int32_t rf = -1;
                    if (fn_unlock_s) fn_unlock_s(g1, g_prev_bufs[k], &rf);
                    if (rf >= 0) close(rf);
                }
                if (!packed && fn_lock_s) {
                    void *va = 0;
                    if (fn_lock_s(g1, g_prev_bufs[k], 0, GRALLOC_USAGE_SW_READ_OFTEN, &rect, &va, -1) == 0 && va) {
                        const uint8_t *src = (const uint8_t *)va;
                        memcpy(yuv_out, src, y_size);
                        const uint8_t *uv = src + y_size;
                        uint8_t *du = yuv_out + y_size;
                        uint8_t *dv = yuv_out + y_size + uv_size;
                        for (size_t i = 0; i < uv_size; i++) {
                            du[i] = uv[i * 2];
                            dv[i] = uv[i * 2 + 1];
                        }
                        packed = 1;
                        int32_t rf = -1;
                        if (fn_unlock_s) fn_unlock_s(g1, g_prev_bufs[k], &rf);
                        if (rf >= 0) close(rf);
                    }
                }

                if (packed) {
                    long w = write(vfd, yuv_out, frame_bytes);
                    if (w == (long)frame_bytes) {
                        written_frames++;
                        if (written_frames == 1 || (written_frames % 60) == 0) {
                            printf("streamed %u frames to %s\n", written_frames, out_path);
                            fflush(0);
                        }
                    }
                }
                __atomic_store_n(&g_prev_free[k], 1, __ATOMIC_RELEASE);
            }
            if (!did_work) usleep(5000);
        }

        if (cdev->ops->flush) cdev->ops->flush(cdev);
        if (fn_release_s) {
            for (int k = 0; k < NUM_PREV_BUFS; k++) {
                if (g_prev_bufs[k]) fn_release_s(g1, g_prev_bufs[k]);
            }
        }
        free(yuv_out);
        close(vfd);
        printf("Stream stopped cleanly (%u frames written).\n", written_frames);
        fflush(0);
        _exit(0);
    }

    /* Pipelined preview warmup (frame_number starts at 0) so CAM-REQ-MGR pipeline is primed and 3A converges */
    uint32_t frame_num = 0;
    int jpeg_submitted = 0;
    __atomic_store_n(&g_jpeg_done, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_preview_done, 0, __ATOMIC_RELEASE);

    for (int iter = 0; iter < 400 && __atomic_load_n(&g_jpeg_done, __ATOMIC_ACQUIRE) == 0; iter++) {
        /* Find a free preview buffer */
        int slot = -1;
        for (int k = 0; k < NUM_PREV_BUFS; k++) {
            if (__atomic_load_n(&g_prev_free[k], __ATOMIC_ACQUIRE)) { slot = k; break; }
        }
        if (slot >= 0) {
            __atomic_store_n(&g_prev_free[slot], 0, __ATOMIC_RELAXED);
            if (!jpeg_submitted && __atomic_load_n(&g_preview_done, __ATOMIC_ACQUIRE) >= 8) {
                jpeg_submitted = 1;
                camera3_stream_buffer_t out_sbs[2];
                memset(out_sbs, 0, sizeof(out_sbs));
                out_sbs[0].stream = &prev_stream;
                out_sbs[0].buffer = &g_prev_bufs[slot];
                out_sbs[0].acquire_fence = -1;
                out_sbs[0].release_fence = -1;
                out_sbs[1].stream = &jpeg_stream;
                out_sbs[1].buffer = &jpeg_buf;
                out_sbs[1].acquire_fence = -1;
                out_sbs[1].release_fence = -1;

                camera3_capture_request_t jreq;
                memset(&jreq, 0, sizeof(jreq));
                jreq.frame_number = frame_num++;
                jreq.settings = still_meta;
                jreq.num_output_buffers = 2;
                jreq.output_buffers = out_sbs;

                printf("Submitting STILL_CAPTURE frame %u (%ux%u JPEG)...\n",
                       jreq.frame_number, width, height);
                fflush(0);
                rc = cdev->ops->process_capture_request(cdev, &jreq);
                if (rc != 0) {
                    printf("ERROR: process_capture_request JPEG failed: %d\n", rc);
                    _exit(12);
                }
            } else if (frame_num < 30) {
                camera3_stream_buffer_t sb;
                memset(&sb, 0, sizeof(sb));
                sb.stream = &prev_stream;
                sb.buffer = &g_prev_bufs[slot];
                sb.acquire_fence = -1;
                sb.release_fence = -1;

                camera3_capture_request_t req;
                memset(&req, 0, sizeof(req));
                req.frame_number = frame_num++;
                req.settings = prev_meta;
                req.num_output_buffers = 1;
                req.output_buffers = &sb;
                rc = cdev->ops->process_capture_request(cdev, &req);
                if (rc != 0) {
                    printf("preview frame %u err=%d\n", req.frame_number, rc);
                    __atomic_store_n(&g_prev_free[slot], 1, __ATOMIC_RELEASE);
                }
            } else {
                __atomic_store_n(&g_prev_free[slot], 1, __ATOMIC_RELEASE);
            }
        }
        usleep(25000);
    }

    int jdone = __atomic_load_n(&g_jpeg_done, __ATOMIC_ACQUIRE);
    if (jdone != 1) {
        printf("ERROR: JPEG capture did not complete (state=%d, prev_done=%d, submitted=%d)\n",
               jdone, __atomic_load_n(&g_preview_done, __ATOMIC_ACQUIRE), jpeg_submitted);
        _exit(13);
    }

    PFN_LOCK fn_lock = (PFN_LOCK)g1->getFunction(g1, GRALLOC1_FUNCTION_LOCK);
    PFN_UNLOCK fn_unlock = (PFN_UNLOCK)g1->getFunction(g1, GRALLOC1_FUNCTION_UNLOCK);
    PFN_RELEASE fn_release = (PFN_RELEASE)g1->getFunction(g1, GRALLOC1_FUNCTION_RELEASE);
    if (!fn_lock) {
        printf("ERROR: gralloc1 LOCK function unavailable\n");
        _exit(14);
    }

    void *vaddr = 0;
    gralloc1_rect_t rect = { 0, 0, (int32_t)jpeg_blob_size, 1 };
    rc = fn_lock(g1, jpeg_buf, 0, GRALLOC_USAGE_SW_READ_OFTEN, &rect, &vaddr, -1);
    if (rc != 0 || !vaddr) {
        printf("ERROR: gralloc1 lock failed: %d\n", rc);
        _exit(14);
    }
    const uint8_t *jb = (const uint8_t *)vaddr;
    uint32_t jsize = 0;
    if (jpeg_max_size >= sizeof(camera3_jpeg_blob_t) && jpeg_max_size <= jpeg_blob_size) {
        const camera3_jpeg_blob_t *t0 = (const camera3_jpeg_blob_t *)(jb + jpeg_max_size - sizeof(camera3_jpeg_blob_t));
        if (t0->jpeg_blob_id == CAMERA3_JPEG_BLOB_ID && t0->jpeg_size > 0 && t0->jpeg_size <= jpeg_max_size) {
            jsize = t0->jpeg_size;
        }
    }
    if (jsize == 0) {
        const camera3_jpeg_blob_t *trailer = (const camera3_jpeg_blob_t *)(jb + jpeg_blob_size - sizeof(camera3_jpeg_blob_t));
        if (trailer->jpeg_blob_id == CAMERA3_JPEG_BLOB_ID && trailer->jpeg_size > 0 && trailer->jpeg_size <= jpeg_blob_size) {
            jsize = trailer->jpeg_size;
        }
    }
    if (jsize == 0) {
        for (uint32_t k = 2; k < jpeg_blob_size; k++) {
            if (jb[k - 1] == 0xFF && jb[k] == 0xD9) jsize = k + 1;
        }
    }
    printf("JPEG READY: magic=%02x%02x size=%u bytes -> %s\n", jb[0], jb[1], jsize, out_path);
    int save_ok = 0;
    if (jsize > 0) {
        int fd = open(out_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            size_t written = 0;
            while (written < jsize) {
                long w = write(fd, jb + written, jsize - written);
                if (w <= 0) break;
                written += (size_t)w;
            }
            if (close(fd) == 0 && written == jsize) {
                save_ok = 1;
                printf("SAVED %zu bytes to %s\n", written, out_path);
            } else {
                printf("ERROR: short write (%zu/%u bytes) to %s\n", written, jsize, out_path);
            }
        } else {
            printf("ERROR: failed to create output path %s (must not already exist or be a symlink)\n", out_path);
        }
    } else {
        printf("ERROR: no JPEG EOI/trailer found in output buffer\n");
    }
    int32_t rel_fence = -1;
    if (fn_unlock) fn_unlock(g1, jpeg_buf, &rel_fence);
    if (rel_fence >= 0) close(rel_fence);

    if (cdev->ops->flush) cdev->ops->flush(cdev);
    if (fn_release) {
        for (int k = 0; k < NUM_PREV_BUFS; k++) {
            if (g_prev_bufs[k]) fn_release(g1, g_prev_bufs[k]);
        }
        if (jpeg_buf) fn_release(g1, jpeg_buf);
    }
    printf(save_ok ? "Camera capture complete.\n" : "Camera capture FAILED.\n");
    fflush(0);
    _exit(save_ok ? 0 : 1);
    return save_ok ? 0 : 1;
}
