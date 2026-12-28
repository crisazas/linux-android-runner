#define _GNU_SOURCE
#include "client_ring.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_memfd_create
#  if defined(__aarch64__)
#    define SYS_memfd_create 279
#  elif defined(__x86_64__)
#    define SYS_memfd_create 319
#  endif
#endif

#ifndef MFD_CLOEXEC
#  define MFD_CLOEXEC 0x0001u
#endif

/* Standard EGL types & constants */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLSurface;
typedef void *EGLContext;
typedef void *EGLImage;
typedef void *EGLImageKHR;
typedef void *EGLSync;
typedef void *EGLSyncKHR;
typedef void *EGLClientBuffer;
typedef void *EGLNativeDisplayType;
typedef void *EGLNativeWindowType;
typedef void *EGLNativePixmapType;
typedef int32_t EGLint;
typedef unsigned int EGLenum;
typedef unsigned int EGLBoolean;
typedef intptr_t EGLAttrib;
typedef uint64_t EGLTime;
typedef uint64_t EGLTimeKHR;
typedef void (*__eglMustCastToProperFunctionPointerType)(void);

#define EGL_FALSE 0
#define EGL_TRUE  1
#define EGL_DONT_CARE ((EGLint)-1)
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_IMAGE   ((EGLImage)0)
#define EGL_NO_SYNC    ((EGLSync)0)

#define EGL_SUCCESS             0x3000
#define EGL_NOT_INITIALIZED     0x3001
#define EGL_BAD_ACCESS          0x3002
#define EGL_BAD_ALLOC           0x3003
#define EGL_BAD_ATTRIBUTE       0x3004
#define EGL_BAD_CONFIG          0x3005
#define EGL_BAD_CONTEXT         0x3006
#define EGL_BAD_CURRENT_SURFACE 0x3007
#define EGL_BAD_DISPLAY         0x3008
#define EGL_BAD_MATCH           0x3009
#define EGL_BAD_NATIVE_PIXMAP   0x300A
#define EGL_BAD_NATIVE_WINDOW   0x300B
#define EGL_BAD_PARAMETER       0x300C
#define EGL_BAD_SURFACE         0x300D

#define EGL_BUFFER_SIZE         0x3020
#define EGL_ALPHA_SIZE          0x3021
#define EGL_BLUE_SIZE           0x3022
#define EGL_GREEN_SIZE          0x3023
#define EGL_RED_SIZE            0x3024
#define EGL_DEPTH_SIZE          0x3025
#define EGL_STENCIL_SIZE        0x3026
#define EGL_CONFIG_CAVEAT       0x3027
#define EGL_CONFIG_ID           0x3028
#define EGL_LEVEL               0x3029
#define EGL_MAX_PBUFFER_HEIGHT  0x302A
#define EGL_MAX_PBUFFER_PIXELS  0x302B
#define EGL_MAX_PBUFFER_WIDTH   0x302C
#define EGL_NATIVE_RENDERABLE   0x302D
#define EGL_NATIVE_VISUAL_ID    0x302E
#define EGL_NATIVE_VISUAL_TYPE  0x302F
#define EGL_SAMPLES             0x3031
#define EGL_SAMPLE_BUFFERS      0x3032
#define EGL_SURFACE_TYPE        0x3033
#define EGL_TRANSPARENT_TYPE    0x3034
#define EGL_NONE                0x3038
#define EGL_LUMINANCE_SIZE      0x303D
#define EGL_ALPHA_MASK_SIZE     0x303E
#define EGL_COLOR_BUFFER_TYPE   0x303F
#define EGL_RENDERABLE_TYPE     0x3040
#define EGL_CONFORMANT          0x3042
#define EGL_RGB_BUFFER          0x308E
#define EGL_PBUFFER_BIT         0x0001
#define EGL_WINDOW_BIT          0x0004
#define EGL_OPENGL_ES2_BIT      0x0004
#define EGL_OPENGL_ES3_BIT      0x0040

#define EGL_VENDOR              0x3053
#define EGL_VERSION             0x3054
#define EGL_EXTENSIONS          0x3055
#define EGL_CLIENT_APIS         0x308D
#define EGL_HEIGHT              0x3056
#define EGL_WIDTH               0x3057
#define EGL_LARGEST_PBUFFER     0x3058
#define EGL_DRAW                0x3059
#define EGL_READ                0x305A
#define EGL_RENDER_BUFFER       0x3086
#define EGL_BACK_BUFFER         0x3084
#define EGL_SWAP_BEHAVIOR       0x3093
#define EGL_BUFFER_DESTROYED    0x3095
#define EGL_BUFFER_AGE_EXT      0x313D

#define EGL_OPENGL_ES_API       0x30A0
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_CONTEXT_MAJOR_VERSION  0x3098
#define EGL_CONTEXT_MINOR_VERSION  0x30FB
#define EGL_CONTEXT_CLIENT_TYPE    0x3097

#define EGL_PLATFORM_WAYLAND_KHR   0x31D8
#define EGL_PLATFORM_SURFACELESS_MESA 0x31DD

#define EGL_GL_TEXTURE_2D_KHR      0x30B1
#define EGL_GL_TEXTURE_LEVEL_KHR   0x30BC
#define EGL_IMAGE_PRESERVED_KHR    0x30D2

#define EGL_SYNC_FENCE_KHR         0x30F9
#define EGL_SYNC_TYPE_KHR          0x30F7
#define EGL_SYNC_STATUS_KHR        0x30F1
#define EGL_SYNC_CONDITION_KHR     0x30F8
#define EGL_SIGNALED_KHR           0x30F2
#define EGL_UNSIGNALED_KHR         0x30F3
#define EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR 0x30F0
#define EGL_SYNC_FLUSH_COMMANDS_BIT_KHR 0x0001
#define EGL_TIMEOUT_EXPIRED_KHR    0x30F5
#define EGL_CONDITION_SATISFIED_KHR 0x30F6
#define EGL_FOREVER_KHR            0xFFFFFFFFFFFFFFFFULL

/* Wayland ABI structures (header-free) */
struct wl_display;
struct wl_surface;
struct wl_event_queue;
struct wl_proxy;
struct wl_registry;
struct wl_shm;
struct wl_shm_pool;
struct wl_buffer;
struct wl_callback;
struct wl_interface {
    const char *name;
    int version;
    int method_count;
    const void *methods;
    int event_count;
    const void *events;
};

struct wl_egl_window {
    const intptr_t version;
    int width;
    int height;
    int dx;
    int dy;
    int attached_width;
    int attached_height;
    void *driver_private;
    void (*resize_callback)(struct wl_egl_window *, void *);
    void (*destroy_window_callback)(struct wl_egl_window *);
    struct wl_surface *surface;
};

#define WL_MARSHAL_FLAG_DESTROY (1u << 0)
#define WL_DISPLAY_GET_REGISTRY 1
#define WL_REGISTRY_BIND        0
#define WL_SHM_CREATE_POOL      0
#define WL_SHM_POOL_CREATE_BUFFER 0
#define WL_SHM_POOL_DESTROY     1
#define WL_BUFFER_DESTROY       0
#define WL_SURFACE_ATTACH       1
#define WL_SURFACE_DAMAGE       2
#define WL_SURFACE_FRAME        3
#define WL_SURFACE_COMMIT       6
#define WL_SURFACE_DAMAGE_BUFFER 9
#define WL_SHM_FORMAT_ABGR8888  0x34324241u

typedef struct wl_event_queue *(*pfn_wl_display_create_queue)(struct wl_display *);
typedef void (*pfn_wl_event_queue_destroy)(struct wl_event_queue *);
typedef int (*pfn_wl_display_roundtrip_queue)(struct wl_display *, struct wl_event_queue *);
typedef int (*pfn_wl_display_dispatch_queue_pending)(struct wl_display *, struct wl_event_queue *);
typedef int (*pfn_wl_display_prepare_read_queue)(struct wl_display *, struct wl_event_queue *);
typedef int (*pfn_wl_display_read_events)(struct wl_display *);
typedef void (*pfn_wl_display_cancel_read)(struct wl_display *);
typedef int (*pfn_wl_display_flush)(struct wl_display *);
typedef int (*pfn_wl_display_get_fd)(struct wl_display *);
typedef void *(*pfn_wl_proxy_create_wrapper)(void *);
typedef void (*pfn_wl_proxy_wrapper_destroy)(void *);
typedef void (*pfn_wl_proxy_destroy)(struct wl_proxy *);
typedef void (*pfn_wl_proxy_set_queue)(struct wl_proxy *, struct wl_event_queue *);
typedef uint32_t (*pfn_wl_proxy_get_version)(struct wl_proxy *);
typedef int (*pfn_wl_proxy_add_listener)(struct wl_proxy *, void (**)(void), void *);
typedef struct wl_proxy *(*pfn_wl_proxy_marshal_flags)(
    struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, uint32_t, ...);

static struct {
    int loaded;
    pfn_wl_display_create_queue create_queue;
    pfn_wl_event_queue_destroy destroy_queue;
    pfn_wl_display_roundtrip_queue roundtrip_queue;
    pfn_wl_display_dispatch_queue_pending dispatch_pending;
    pfn_wl_display_prepare_read_queue prepare_read;
    pfn_wl_display_read_events read_events;
    pfn_wl_display_cancel_read cancel_read;
    pfn_wl_display_flush flush;
    pfn_wl_display_get_fd get_fd;
    pfn_wl_proxy_create_wrapper create_wrapper;
    pfn_wl_proxy_wrapper_destroy wrapper_destroy;
    pfn_wl_proxy_destroy proxy_destroy;
    pfn_wl_proxy_set_queue set_queue;
    pfn_wl_proxy_get_version get_version;
    pfn_wl_proxy_add_listener add_listener;
    pfn_wl_proxy_marshal_flags marshal_flags;
    const struct wl_interface *iface_registry;
    const struct wl_interface *iface_shm;
    const struct wl_interface *iface_shm_pool;
    const struct wl_interface *iface_buffer;
    const struct wl_interface *iface_callback;
} g_wl;

static int ensure_wl_syms(void) {
    if (g_wl.loaded) return g_wl.loaded > 0;
    void *h = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!h) { g_wl.loaded = -1; return 0; }
    g_wl.create_queue = (pfn_wl_display_create_queue)dlsym(h, "wl_display_create_queue");
    g_wl.destroy_queue = (pfn_wl_event_queue_destroy)dlsym(h, "wl_event_queue_destroy");
    g_wl.roundtrip_queue = (pfn_wl_display_roundtrip_queue)dlsym(h, "wl_display_roundtrip_queue");
    g_wl.dispatch_pending = (pfn_wl_display_dispatch_queue_pending)dlsym(h, "wl_display_dispatch_queue_pending");
    g_wl.prepare_read = (pfn_wl_display_prepare_read_queue)dlsym(h, "wl_display_prepare_read_queue");
    g_wl.read_events = (pfn_wl_display_read_events)dlsym(h, "wl_display_read_events");
    g_wl.cancel_read = (pfn_wl_display_cancel_read)dlsym(h, "wl_display_cancel_read");
    g_wl.flush = (pfn_wl_display_flush)dlsym(h, "wl_display_flush");
    g_wl.get_fd = (pfn_wl_display_get_fd)dlsym(h, "wl_display_get_fd");
    g_wl.create_wrapper = (pfn_wl_proxy_create_wrapper)dlsym(h, "wl_proxy_create_wrapper");
    g_wl.wrapper_destroy = (pfn_wl_proxy_wrapper_destroy)dlsym(h, "wl_proxy_wrapper_destroy");
    g_wl.proxy_destroy = (pfn_wl_proxy_destroy)dlsym(h, "wl_proxy_destroy");
    g_wl.set_queue = (pfn_wl_proxy_set_queue)dlsym(h, "wl_proxy_set_queue");
    g_wl.get_version = (pfn_wl_proxy_get_version)dlsym(h, "wl_proxy_get_version");
    g_wl.add_listener = (pfn_wl_proxy_add_listener)dlsym(h, "wl_proxy_add_listener");
    g_wl.marshal_flags = (pfn_wl_proxy_marshal_flags)dlsym(h, "wl_proxy_marshal_flags");
    g_wl.iface_registry = (const struct wl_interface *)dlsym(h, "wl_registry_interface");
    g_wl.iface_shm = (const struct wl_interface *)dlsym(h, "wl_shm_interface");
    g_wl.iface_shm_pool = (const struct wl_interface *)dlsym(h, "wl_shm_pool_interface");
    g_wl.iface_buffer = (const struct wl_interface *)dlsym(h, "wl_buffer_interface");
    g_wl.iface_callback = (const struct wl_interface *)dlsym(h, "wl_callback_interface");
    g_wl.loaded = (g_wl.create_queue && g_wl.marshal_flags && g_wl.iface_shm && g_wl.iface_buffer) ? 1 : -1;
    return g_wl.loaded > 0;
}

typedef struct {
    struct wl_display *wl_dpy;
    int initialized;
    int swap_interval;
    lar_egl_config_info_t configs[32];
    int config_count;
} lar_egl_display_t;

typedef struct {
    uint64_t host_surf_id;
    lar_egl_display_t *dpy;
    int is_pbuffer;
    struct wl_egl_window *win;
    int width;
    int height;
    int config_id;

    /* Private Wayland queue + 4 KB wl_shm pool for 32-byte zero-copy AHB tokens */
    struct wl_event_queue *queue;
    struct wl_display *dpy_wrapper;
    struct wl_surface *surf_wrapper;
    struct wl_registry *registry;
    struct wl_shm *shm;
    int shm_fd;
    uint8_t *shm_mem;
    struct wl_shm_pool *shm_pool;
    struct wl_buffer *wl_bufs[3];
    int buf_idx;
    struct wl_callback *frame_cb;
    int frame_pending;
} lar_egl_surface_t;

typedef struct {
    uint64_t host_ctx_id;
    lar_egl_display_t *dpy;
    int config_id;
    int client_version;
    lar_ctx_shadow_t *shadow;
} lar_egl_context_t;

static pthread_mutex_t g_egl_lock = PTHREAD_MUTEX_INITIALIZER;
static lar_egl_display_t g_displays[16];
static int g_display_count = 0;

static __thread EGLint g_egl_error = EGL_SUCCESS;
static __thread EGLenum g_egl_api = EGL_OPENGL_ES_API;
static __thread lar_egl_display_t *g_cur_dpy = NULL;
static __thread lar_egl_surface_t *g_cur_draw = NULL;
static __thread lar_egl_surface_t *g_cur_read = NULL;
static __thread lar_egl_context_t *g_cur_ctx = NULL;

static void set_egl_err(EGLint err) { g_egl_error = err; }

/* Wayland listeners for private shm & frame callbacks */
static void on_reg_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
    lar_egl_surface_t *s = (lar_egl_surface_t *)data;
    if (strcmp(iface, "wl_shm") == 0 && !s->shm) {
        uint32_t v = ver < 1 ? ver : 1;
        s->shm = (struct wl_shm *)g_wl.marshal_flags(
            (struct wl_proxy *)reg, WL_REGISTRY_BIND, g_wl.iface_shm, v, 0, name, iface, v, NULL);
    }
}
static void on_reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}
static const void *g_reg_listener[2] = { (const void *)on_reg_global, (const void *)on_reg_remove };

static void on_frame_done(void *data, struct wl_callback *cb, uint32_t cb_data) {
    (void)cb_data;
    lar_egl_surface_t *s = (lar_egl_surface_t *)data;
    if (s->frame_cb == cb) {
        s->frame_cb = NULL;
        s->frame_pending = 0;
    }
    if (g_wl.proxy_destroy) g_wl.proxy_destroy((struct wl_proxy *)cb);
}
static const void *g_cb_listener[1] = { (const void *)on_frame_done };

static int ensure_surface_wl_token_pool(lar_egl_surface_t *s) {
    if (s->wl_bufs[0]) return 1;
    if (!s->dpy || !s->dpy->wl_dpy || !s->win || !s->win->surface) return 0;
    if (!ensure_wl_syms()) return 0;

    s->queue = g_wl.create_queue(s->dpy->wl_dpy);
    if (!s->queue) return 0;
    s->dpy_wrapper = (struct wl_display *)g_wl.create_wrapper(s->dpy->wl_dpy);
    g_wl.set_queue((struct wl_proxy *)s->dpy_wrapper, s->queue);
    s->surf_wrapper = (struct wl_surface *)g_wl.create_wrapper(s->win->surface);
    g_wl.set_queue((struct wl_proxy *)s->surf_wrapper, s->queue);

    s->registry = (struct wl_registry *)g_wl.marshal_flags(
        (struct wl_proxy *)s->dpy_wrapper, WL_DISPLAY_GET_REGISTRY, g_wl.iface_registry, 1, 0, NULL);
    if (!s->registry) return 0;
    g_wl.add_listener((struct wl_proxy *)s->registry, (void (**)(void))g_reg_listener, s);
    g_wl.roundtrip_queue(s->dpy->wl_dpy, s->queue);
    if (!s->shm) return 0;

    int fd = (int)syscall(SYS_memfd_create, "lar-ahb-tok", MFD_CLOEXEC);
    if (fd < 0) return 0;
    if (ftruncate(fd, 4096) != 0) { close(fd); return 0; }
    uint8_t *mem = (uint8_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mem == MAP_FAILED) { close(fd); return 0; }
    memset(mem, 0, 4096);

    struct wl_shm_pool *pool = (struct wl_shm_pool *)g_wl.marshal_flags(
        (struct wl_proxy *)s->shm, WL_SHM_CREATE_POOL, g_wl.iface_shm_pool, 1, 0, NULL, fd, 4096);
    if (!pool) { munmap(mem, 4096); close(fd); return 0; }

    /* Create 3 tiny 8x1 (32-byte) buffers at offsets 0, 256, 512 inside the 4 KB pool */
    for (int i = 0; i < 3; i++) {
        s->wl_bufs[i] = (struct wl_buffer *)g_wl.marshal_flags(
            (struct wl_proxy *)pool, WL_SHM_POOL_CREATE_BUFFER, g_wl.iface_buffer, 1, 0,
            NULL, i * 256, 8, 1, 32, WL_SHM_FORMAT_ABGR8888);
    }
    s->shm_fd = fd;
    s->shm_mem = mem;
    s->shm_pool = pool;
    return s->wl_bufs[0] != NULL;
}

static void destroy_surface_wl_token_pool(lar_egl_surface_t *s) {
    if (s->frame_cb) {
        if (g_wl.proxy_destroy) g_wl.proxy_destroy((struct wl_proxy *)s->frame_cb);
        s->frame_cb = NULL;
    }
    for (int i = 0; i < 3; i++) {
        if (s->wl_bufs[i]) {
            g_wl.marshal_flags((struct wl_proxy *)s->wl_bufs[i], WL_BUFFER_DESTROY, NULL, 1, WL_MARSHAL_FLAG_DESTROY);
            s->wl_bufs[i] = NULL;
        }
    }
    if (s->shm_pool) {
        g_wl.marshal_flags((struct wl_proxy *)s->shm_pool, WL_SHM_POOL_DESTROY, NULL, 1, WL_MARSHAL_FLAG_DESTROY);
        s->shm_pool = NULL;
    }
    if (s->shm_mem) { munmap(s->shm_mem, 4096); s->shm_mem = NULL; }
    if (s->shm_fd >= 0) { close(s->shm_fd); s->shm_fd = -1; }
    if (s->shm) { if (g_wl.proxy_destroy) g_wl.proxy_destroy((struct wl_proxy *)s->shm); s->shm = NULL; }
    if (s->registry) { if (g_wl.proxy_destroy) g_wl.proxy_destroy((struct wl_proxy *)s->registry); s->registry = NULL; }
    if (s->surf_wrapper) { g_wl.wrapper_destroy(s->surf_wrapper); s->surf_wrapper = NULL; }
    if (s->dpy_wrapper) { g_wl.wrapper_destroy(s->dpy_wrapper); s->dpy_wrapper = NULL; }
    if (s->queue) { g_wl.destroy_queue(s->queue); s->queue = NULL; }
}

static void wait_frame_bounded_ms(struct wl_display *dpy, struct wl_event_queue *q, int max_ms) {
    struct timespec t0, now;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int fd = g_wl.get_fd(dpy);
    while (1) {
        g_wl.dispatch_pending(dpy, q);
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - t0.tv_sec) * 1000L + (now.tv_nsec - t0.tv_nsec) / 1000000L;
        if (elapsed >= max_ms) break;
        if (g_wl.prepare_read(dpy, q) == 0) {
            g_wl.flush(dpy);
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
            int r = poll(&pfd, 1, (int)(max_ms - elapsed));
            if (r > 0 && (pfd.revents & POLLIN)) {
                g_wl.read_events(dpy);
                g_wl.dispatch_pending(dpy, q);
            } else {
                g_wl.cancel_read(dpy);
                break;
            }
        }
        break;
    }
}

static lar_egl_display_t *get_or_create_display(struct wl_display *wl_dpy) {
    pthread_mutex_lock(&g_egl_lock);
    for (int i = 0; i < g_display_count; i++) {
        if (g_displays[i].wl_dpy == wl_dpy) {
            pthread_mutex_unlock(&g_egl_lock);
            return &g_displays[i];
        }
    }
    if (g_display_count >= 16) {
        pthread_mutex_unlock(&g_egl_lock);
        return &g_displays[0];
    }
    lar_egl_display_t *d = &g_displays[g_display_count++];
    memset(d, 0, sizeof(*d));
    d->wl_dpy = wl_dpy;
    d->swap_interval = 1;
    pthread_mutex_unlock(&g_egl_lock);
    return d;
}

/* ---------- Standard EGL 1.5 + KHR/EXT entry points ---------- */

__attribute__((visibility("default")))
EGLint eglGetError(void) {
    EGLint e = g_egl_error;
    g_egl_error = EGL_SUCCESS;
    return e;
}

__attribute__((visibility("default")))
EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id) {
    set_egl_err(EGL_SUCCESS);
    return (EGLDisplay)get_or_create_display((struct wl_display *)display_id);
}

__attribute__((visibility("default")))
EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const EGLAttrib *attrib_list) {
    (void)attrib_list;
    set_egl_err(EGL_SUCCESS);
    if (platform == EGL_PLATFORM_WAYLAND_KHR) {
        return (EGLDisplay)get_or_create_display((struct wl_display *)native_display);
    }
    if (platform == EGL_PLATFORM_SURFACELESS_MESA) {
        return (EGLDisplay)get_or_create_display(NULL);
    }
    return (EGLDisplay)get_or_create_display((struct wl_display *)native_display);
}

__attribute__((visibility("default")))
EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attrib_list) {
    (void)attrib_list;
    return eglGetPlatformDisplay(platform, native_display, NULL);
}

__attribute__((visibility("default")))
EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    if (!d) { set_egl_err(EGL_BAD_DISPLAY); return EGL_FALSE; }
    if (!d->initialized) {
        lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_INIT, NULL, 0);
        if (!shm || shm->reply_status != 0) {
            set_egl_err(EGL_NOT_INITIALIZED);
            return EGL_FALSE;
        }
        shm = lar_ring_call_sync(LAR_OP_EGL_GET_CONFIGS, NULL, 0);
        if (shm && shm->reply_len >= sizeof(lar_egl_config_info_t)) {
            int n = (int)(shm->reply_len / sizeof(lar_egl_config_info_t));
            if (n > 32) n = 32;
            memcpy(d->configs, shm->reply_data, (size_t)n * sizeof(lar_egl_config_info_t));
            d->config_count = n;
        }
        if (d->config_count == 0) {
            /* Safe default RGBA8888 + D24S8 config */
            d->configs[0] = (lar_egl_config_info_t){
                .config_id = 1, .red_size = 8, .green_size = 8, .blue_size = 8, .alpha_size = 8,
                .depth_size = 24, .stencil_size = 8, .sample_buffers = 0, .samples = 0,
                .surface_type = EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
                .renderable_type = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT,
                .buffer_size = 32, .native_visual_id = 1,
            };
            d->config_count = 1;
        }
        d->initialized = 1;
    }
    if (major) *major = 1;
    if (minor) *minor = 5;
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglTerminate(EGLDisplay dpy) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    if (!d) { set_egl_err(EGL_BAD_DISPLAY); return EGL_FALSE; }
    d->initialized = 0;
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
const char *eglQueryString(EGLDisplay dpy, EGLint name) {
    set_egl_err(EGL_SUCCESS);
    if (dpy == EGL_NO_DISPLAY) {
        if (name == EGL_EXTENSIONS) {
            return "EGL_EXT_client_extensions EGL_EXT_platform_base EGL_EXT_platform_wayland "
                   "EGL_KHR_platform_wayland EGL_MESA_platform_surfaceless "
                   "EGL_KHR_client_get_all_proc_addresses";
        }
        return NULL;
    }
    switch (name) {
    case EGL_VENDOR:      return "LinuxRunner Native Android EGL";
    case EGL_VERSION:     return "1.5 LinuxRunner";
    case EGL_CLIENT_APIS: return "OpenGL_ES";
    case EGL_EXTENSIONS:
        return "EGL_KHR_image EGL_KHR_image_base EGL_KHR_gl_texture_2D_image "
               "EGL_KHR_gl_renderbuffer_image EGL_KHR_fence_sync EGL_KHR_wait_sync "
               "EGL_KHR_create_context EGL_KHR_surfaceless_context EGL_KHR_no_config_context "
               "EGL_KHR_swap_buffers_with_damage EGL_EXT_swap_buffers_with_damage "
               "EGL_EXT_buffer_age EGL_KHR_platform_wayland EGL_EXT_platform_wayland "
               "EGL_MESA_platform_surfaceless EGL_KHR_get_all_proc_addresses";
    default:
        set_egl_err(EGL_BAD_PARAMETER);
        return NULL;
    }
}

__attribute__((visibility("default")))
EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    if (!d || !d->initialized) { set_egl_err(EGL_NOT_INITIALIZED); return EGL_FALSE; }
    if (!num_config) { set_egl_err(EGL_BAD_PARAMETER); return EGL_FALSE; }
    if (!configs) {
        *num_config = d->config_count;
        set_egl_err(EGL_SUCCESS);
        return EGL_TRUE;
    }
    int n = d->config_count < config_size ? d->config_count : config_size;
    for (int i = 0; i < n; i++) configs[i] = (EGLConfig)(uintptr_t)d->configs[i].config_id;
    *num_config = n;
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

static int config_matches(const lar_egl_config_info_t *c, const EGLint *attribs) {
    if (!attribs) return 1;
    for (int i = 0; attribs[i] != EGL_NONE; i += 2) {
        EGLint k = attribs[i], v = attribs[i + 1];
        if (v == EGL_DONT_CARE) continue;
        switch (k) {
        case EGL_RED_SIZE:       if (c->red_size < v) return 0; break;
        case EGL_GREEN_SIZE:     if (c->green_size < v) return 0; break;
        case EGL_BLUE_SIZE:      if (c->blue_size < v) return 0; break;
        case EGL_ALPHA_SIZE:     if (c->alpha_size < v) return 0; break;
        case EGL_DEPTH_SIZE:     if (c->depth_size < v) return 0; break;
        case EGL_STENCIL_SIZE:   if (c->stencil_size < v) return 0; break;
        case EGL_SAMPLES:        if (c->samples < v) return 0; break;
        case EGL_SAMPLE_BUFFERS: if (c->sample_buffers < v) return 0; break;
        case EGL_SURFACE_TYPE:   if ((c->surface_type & v) != v) return 0; break;
        case EGL_RENDERABLE_TYPE:if ((c->renderable_type & v) != v) return 0; break;
        case EGL_CONFIG_ID:      if ((EGLint)c->config_id != v) return 0; break;
        default: break;
        }
    }
    return 1;
}

__attribute__((visibility("default")))
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    if (!d || !d->initialized) { set_egl_err(EGL_NOT_INITIALIZED); return EGL_FALSE; }
    if (!num_config) { set_egl_err(EGL_BAD_PARAMETER); return EGL_FALSE; }
    int matched = 0;
    for (int i = 0; i < d->config_count; i++) {
        if (config_matches(&d->configs[i], attrib_list)) {
            if (configs && matched < config_size) {
                configs[matched] = (EGLConfig)(uintptr_t)d->configs[i].config_id;
            }
            matched++;
        }
    }
    if (matched == 0 && d->config_count > 0) {
        /* Fallback to first config so callers with loose attribs never fail */
        if (configs && config_size > 0) configs[0] = (EGLConfig)(uintptr_t)d->configs[0].config_id;
        matched = 1;
    }
    *num_config = (configs && matched > config_size) ? config_size : matched;
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

static const lar_egl_config_info_t *find_config(lar_egl_display_t *d, EGLConfig cfg) {
    uint32_t id = (uint32_t)(uintptr_t)cfg;
    for (int i = 0; i < d->config_count; i++) {
        if (d->configs[i].config_id == id) return &d->configs[i];
    }
    return d->config_count > 0 ? &d->configs[0] : NULL;
}

__attribute__((visibility("default")))
EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    if (!d || !d->initialized || !value) { set_egl_err(EGL_BAD_PARAMETER); return EGL_FALSE; }
    const lar_egl_config_info_t *c = find_config(d, config);
    if (!c) { set_egl_err(EGL_BAD_CONFIG); return EGL_FALSE; }
    switch (attribute) {
    case EGL_CONFIG_ID:          *value = (EGLint)c->config_id; break;
    case EGL_RED_SIZE:           *value = c->red_size; break;
    case EGL_GREEN_SIZE:         *value = c->green_size; break;
    case EGL_BLUE_SIZE:          *value = c->blue_size; break;
    case EGL_ALPHA_SIZE:         *value = c->alpha_size; break;
    case EGL_DEPTH_SIZE:         *value = c->depth_size; break;
    case EGL_STENCIL_SIZE:       *value = c->stencil_size; break;
    case EGL_SAMPLE_BUFFERS:     *value = c->sample_buffers; break;
    case EGL_SAMPLES:            *value = c->samples; break;
    case EGL_SURFACE_TYPE:       *value = c->surface_type; break;
    case EGL_RENDERABLE_TYPE:    *value = c->renderable_type; break;
    case EGL_CONFORMANT:         *value = c->renderable_type; break;
    case EGL_BUFFER_SIZE:        *value = c->buffer_size; break;
    case EGL_NATIVE_VISUAL_ID:   *value = c->native_visual_id; break;
    case EGL_NATIVE_VISUAL_TYPE: *value = 0; break;
    case EGL_NATIVE_RENDERABLE:  *value = EGL_TRUE; break;
    case EGL_CONFIG_CAVEAT:      *value = EGL_NONE; break;
    case EGL_COLOR_BUFFER_TYPE:  *value = EGL_RGB_BUFFER; break;
    case EGL_TRANSPARENT_TYPE:   *value = EGL_NONE; break;
    case EGL_LEVEL:              *value = 0; break;
    case EGL_LUMINANCE_SIZE:     *value = 0; break;
    case EGL_ALPHA_MASK_SIZE:    *value = 0; break;
    case EGL_MAX_PBUFFER_WIDTH:  *value = 4096; break;
    case EGL_MAX_PBUFFER_HEIGHT: *value = 4096; break;
    case EGL_MAX_PBUFFER_PIXELS: *value = 4096 * 4096; break;
    default:                     *value = 0; break;
    }
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    (void)attrib_list;
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    struct wl_egl_window *w = (struct wl_egl_window *)win;
    if (!d || !d->initialized || !w) { set_egl_err(EGL_BAD_NATIVE_WINDOW); return EGL_NO_SURFACE; }
    int width = w->width > 0 ? w->width : 1;
    int height = w->height > 0 ? w->height : 1;
    const lar_egl_config_info_t *cfg = find_config(d, config);
    struct __attribute__((packed)) {
        uint32_t config_id;
        int32_t width;
        int32_t height;
        int32_t depth_size;
        int32_t stencil_size;
        int32_t alpha_size;
    } req = {
        .config_id = cfg ? cfg->config_id : 1u,
        .width = width,
        .height = height,
        .depth_size = cfg ? cfg->depth_size : 24,
        .stencil_size = cfg ? cfg->stencil_size : 8,
        .alpha_size = cfg ? cfg->alpha_size : 8,
    };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_CREATE_WINDOW_SURFACE, &req, sizeof(req));
    if (!shm || shm->reply_u64 == 0) { set_egl_err(EGL_BAD_ALLOC); return EGL_NO_SURFACE; }

    lar_egl_surface_t *s = (lar_egl_surface_t *)calloc(1, sizeof(*s));
    if (!s) return EGL_NO_SURFACE;
    s->host_surf_id = shm->reply_u64;
    s->dpy = d;
    s->win = w;
    s->width = width;
    s->height = height;
    s->config_id = (int)req.config_id;
    s->shm_fd = -1;
    set_egl_err(EGL_SUCCESS);
    return (EGLSurface)s;
}

__attribute__((visibility("default")))
EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config, void *native_window, const EGLAttrib *attrib_list) {
    (void)attrib_list;
    return eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)native_window, NULL);
}

__attribute__((visibility("default")))
EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config, void *native_window, const EGLint *attrib_list) {
    return eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)native_window, attrib_list);
}

__attribute__((visibility("default")))
EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    if (!d || !d->initialized) { set_egl_err(EGL_NOT_INITIALIZED); return EGL_NO_SURFACE; }
    int width = 1, height = 1;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_WIDTH) width = attrib_list[i + 1];
            else if (attrib_list[i] == EGL_HEIGHT) height = attrib_list[i + 1];
        }
    }
    if (width <= 0) width = 1;
    if (height <= 0) height = 1;
    const lar_egl_config_info_t *cfg = find_config(d, config);
    struct __attribute__((packed)) {
        uint32_t config_id;
        int32_t width;
        int32_t height;
    } req = { .config_id = cfg ? cfg->config_id : 1u, .width = width, .height = height };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_CREATE_PBUFFER_SURFACE, &req, sizeof(req));
    if (!shm || shm->reply_u64 == 0) { set_egl_err(EGL_BAD_ALLOC); return EGL_NO_SURFACE; }

    lar_egl_surface_t *s = (lar_egl_surface_t *)calloc(1, sizeof(*s));
    if (!s) return EGL_NO_SURFACE;
    s->host_surf_id = shm->reply_u64;
    s->dpy = d;
    s->is_pbuffer = 1;
    s->width = width;
    s->height = height;
    s->config_id = (int)req.config_id;
    s->shm_fd = -1;
    set_egl_err(EGL_SUCCESS);
    return (EGLSurface)s;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    (void)dpy;
    lar_egl_surface_t *s = (lar_egl_surface_t *)surface;
    if (!s) return EGL_TRUE;
    uint64_t sid = s->host_surf_id;
    lar_ring_call_sync(LAR_OP_EGL_DESTROY_SURFACE, &sid, sizeof(sid));
    destroy_surface_wl_token_pool(s);
    if (g_cur_draw == s) g_cur_draw = NULL;
    if (g_cur_read == s) g_cur_read = NULL;
    free(s);
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value) {
    (void)dpy;
    lar_egl_surface_t *s = (lar_egl_surface_t *)surface;
    if (!s || !value) { set_egl_err(EGL_BAD_SURFACE); return EGL_FALSE; }
    switch (attribute) {
    case EGL_WIDTH:         *value = s->win ? s->win->width : s->width; break;
    case EGL_HEIGHT:        *value = s->win ? s->win->height : s->height; break;
    case EGL_CONFIG_ID:     *value = s->config_id; break;
    case EGL_RENDER_BUFFER: *value = EGL_BACK_BUFFER; break;
    case EGL_SWAP_BEHAVIOR: *value = EGL_BUFFER_DESTROYED; break;
    case EGL_BUFFER_AGE_EXT:*value = 0; break;
    default:                *value = 0; break;
    }
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglBindAPI(EGLenum api) {
    if (api != EGL_OPENGL_ES_API) {
        set_egl_err(EGL_BAD_PARAMETER);
        return EGL_FALSE;
    }
    g_egl_api = api;
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLenum eglQueryAPI(void) { return g_egl_api; }

__attribute__((visibility("default")))
EGLBoolean eglWaitClient(void) {
    lar_ring_kick(lar_ring_get_conn());
    return EGL_TRUE;
}
__attribute__((visibility("default")))
EGLBoolean eglWaitGL(void) { return eglWaitClient(); }
__attribute__((visibility("default")))
EGLBoolean eglWaitNative(EGLint engine) { (void)engine; return EGL_TRUE; }

__attribute__((visibility("default")))
EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context, const EGLint *attrib_list) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    if (!d || !d->initialized) { set_egl_err(EGL_NOT_INITIALIZED); return EGL_NO_CONTEXT; }
    int major = 3, minor = 0;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_CONTEXT_MAJOR_VERSION) major = attrib_list[i + 1];
            else if (attrib_list[i] == EGL_CONTEXT_MINOR_VERSION) minor = attrib_list[i + 1];
        }
    }
    lar_egl_context_t *share = (lar_egl_context_t *)share_context;
    struct __attribute__((packed)) {
        uint32_t config_id;
        int32_t major;
        int32_t minor;
        uint64_t share_host_ctx;
    } req = {
        .config_id = config ? (uint32_t)(uintptr_t)config : 1u,
        .major = major,
        .minor = minor,
        .share_host_ctx = share ? share->host_ctx_id : 0ULL,
    };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_CREATE_CONTEXT, &req, sizeof(req));
    if (!shm || shm->reply_u64 == 0) {
        set_egl_err(EGL_BAD_CONTEXT);
        return EGL_NO_CONTEXT;
    }

    lar_egl_context_t *ctx = (lar_egl_context_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return EGL_NO_CONTEXT;
    ctx->host_ctx_id = shm->reply_u64;
    ctx->dpy = d;
    ctx->config_id = (int)req.config_id;
    ctx->client_version = major;
    ctx->shadow = lar_ctx_shadow_create(ctx->host_ctx_id);
    set_egl_err(EGL_SUCCESS);
    return (EGLContext)ctx;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx_in) {
    (void)dpy;
    lar_egl_context_t *ctx = (lar_egl_context_t *)ctx_in;
    if (!ctx) return EGL_TRUE;
    uint64_t cid = ctx->host_ctx_id;
    lar_ring_call_sync(LAR_OP_EGL_DESTROY_CONTEXT, &cid, sizeof(cid));
    /* Per EGL 1.5 spec: if ctx is currently bound on this thread, keep it valid
     * (and keep its GL shadow state alive) until eglMakeCurrent unbinds it. */
    if (g_cur_ctx != ctx) {
        lar_ctx_shadow_destroy(ctx->shadow);
        free(ctx);
    }
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx_in) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    lar_egl_surface_t *ds = (lar_egl_surface_t *)draw;
    lar_egl_surface_t *rs = (lar_egl_surface_t *)read;
    lar_egl_context_t *ctx = (lar_egl_context_t *)ctx_in;

    /* Sync window resize before making current so FBO 0 has the exact latest dimensions */
    if (ds && ds->win && (ds->win->width != ds->width || ds->win->height != ds->height)) {
        ds->width = ds->win->width > 0 ? ds->win->width : 1;
        ds->height = ds->win->height > 0 ? ds->win->height : 1;
        struct __attribute__((packed)) {
            uint64_t surf_id;
            int32_t width;
            int32_t height;
        } rreq = { ds->host_surf_id, ds->width, ds->height };
        lar_ring_send_async(LAR_OP_EGL_RESIZE_SURFACE, &rreq, sizeof(rreq));
    }

    struct __attribute__((packed)) {
        uint64_t draw_id;
        uint64_t read_id;
        uint64_t ctx_id;
    } req = {
        .draw_id = ds ? ds->host_surf_id : 0ULL,
        .read_id = rs ? rs->host_surf_id : 0ULL,
        .ctx_id = ctx ? ctx->host_ctx_id : 0ULL,
    };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_MAKE_CURRENT, &req, sizeof(req));
    if (!shm || shm->reply_status != 0) {
        set_egl_err(EGL_BAD_MATCH);
        return EGL_FALSE;
    }
    g_cur_dpy = ctx ? d : NULL;
    g_cur_draw = ctx ? ds : NULL;
    g_cur_read = ctx ? rs : NULL;
    g_cur_ctx = ctx;
    lar_ring_set_current_shadow(ctx ? ctx->shadow : NULL);
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLContext eglGetCurrentContext(void) { return (EGLContext)g_cur_ctx; }
__attribute__((visibility("default")))
EGLSurface eglGetCurrentSurface(EGLint readdraw) {
    return (EGLSurface)(readdraw == EGL_READ ? g_cur_read : g_cur_draw);
}
__attribute__((visibility("default")))
EGLDisplay eglGetCurrentDisplay(void) { return (EGLDisplay)g_cur_dpy; }

__attribute__((visibility("default")))
EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx_in, EGLint attribute, EGLint *value) {
    (void)dpy;
    lar_egl_context_t *ctx = (lar_egl_context_t *)ctx_in;
    if (!ctx || !value) { set_egl_err(EGL_BAD_CONTEXT); return EGL_FALSE; }
    switch (attribute) {
    case EGL_CONFIG_ID:            *value = ctx->config_id; break;
    case EGL_CONTEXT_CLIENT_TYPE:  *value = EGL_OPENGL_ES_API; break;
    case EGL_CONTEXT_CLIENT_VERSION:*value = ctx->client_version; break;
    case EGL_RENDER_BUFFER:        *value = EGL_BACK_BUFFER; break;
    default:                       *value = 0; break;
    }
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglReleaseThread(void) {
    if (g_cur_ctx) {
        eglMakeCurrent((EGLDisplay)g_cur_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    if (d) d->swap_interval = interval;
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglSurfaceAttrib(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint value) {
    (void)dpy; (void)surface; (void)attribute; (void)value;
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLSurface eglCreatePbufferFromClientBuffer(
    EGLDisplay dpy, EGLenum buftype, EGLClientBuffer buffer, EGLConfig config, const EGLint *attrib_list
) {
    (void)dpy; (void)buftype; (void)buffer; (void)config; (void)attrib_list;
    set_egl_err(EGL_BAD_MATCH);
    return EGL_NO_SURFACE;
}

__attribute__((visibility("default")))
EGLSurface eglCreatePixmapSurface(
    EGLDisplay dpy, EGLConfig config, EGLNativePixmapType pixmap, const EGLint *attrib_list
) {
    (void)dpy; (void)config; (void)pixmap; (void)attrib_list;
    set_egl_err(EGL_BAD_MATCH);
    return EGL_NO_SURFACE;
}

__attribute__((visibility("default")))
EGLSurface eglCreatePlatformPixmapSurface(
    EGLDisplay dpy, EGLConfig config, void *native_pixmap, const EGLAttrib *attrib_list
) {
    (void)dpy; (void)config; (void)native_pixmap; (void)attrib_list;
    set_egl_err(EGL_BAD_MATCH);
    return EGL_NO_SURFACE;
}

__attribute__((visibility("default")))
EGLBoolean eglCopyBuffers(EGLDisplay dpy, EGLSurface surface, EGLNativePixmapType target) {
    (void)dpy; (void)surface; (void)target;
    set_egl_err(EGL_BAD_MATCH);
    return EGL_FALSE;
}

__attribute__((visibility("default")))
EGLBoolean eglBindTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer) {
    (void)dpy; (void)surface; (void)buffer;
    set_egl_err(EGL_BAD_SURFACE);
    return EGL_FALSE;
}

__attribute__((visibility("default")))
EGLBoolean eglReleaseTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer) {
    (void)dpy; (void)surface; (void)buffer;
    set_egl_err(EGL_BAD_SURFACE);
    return EGL_FALSE;
}

__attribute__((visibility("default")))
EGLBoolean eglQueryDisplayAttribEXT(EGLDisplay dpy, EGLint attribute, EGLAttrib *value) {
    (void)dpy; (void)attribute; (void)value;
    set_egl_err(EGL_BAD_ATTRIBUTE);
    return EGL_FALSE;
}

__attribute__((visibility("default")))
const char *eglQueryDeviceStringEXT(void *device, EGLint name) {
    (void)device; (void)name;
    set_egl_err(EGL_BAD_PARAMETER);
    return NULL;
}

__attribute__((visibility("default")))
EGLBoolean eglQueryDeviceAttribEXT(void *device, EGLint attribute, EGLAttrib *value) {
    (void)device; (void)attribute; (void)value;
    set_egl_err(EGL_BAD_ATTRIBUTE);
    return EGL_FALSE;
}

__attribute__((visibility("default")))
EGLBoolean eglQueryDevicesEXT(EGLint max_devices, void **devices, EGLint *num_devices) {
    (void)max_devices; (void)devices;
    if (num_devices) *num_devices = 0;
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    lar_egl_display_t *d = (lar_egl_display_t *)dpy;
    lar_egl_surface_t *s = (lar_egl_surface_t *)surface;
    if (!s || s->is_pbuffer) { set_egl_err(EGL_SUCCESS); return EGL_TRUE; }

    int next_w = s->win ? s->win->width : s->width;
    int next_h = s->win ? s->win->height : s->height;
    if (next_w <= 0) next_w = 1;
    if (next_h <= 0) next_h = 1;

    struct __attribute__((packed)) {
        uint64_t surf_id;
        int32_t next_width;
        int32_t next_height;
    } req = { s->host_surf_id, next_w, next_h };

    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_SWAP_BUFFERS, &req, sizeof(req));
    if (!shm || shm->reply_len < sizeof(lar_egl_swap_reply_t)) {
        set_egl_err(EGL_BAD_SURFACE);
        return EGL_FALSE;
    }
    lar_egl_swap_reply_t rep;
    memcpy(&rep, shm->reply_data, sizeof(rep));
    s->width = next_w;
    s->height = next_h;

    if (rep.ahb_token != 0 && ensure_surface_wl_token_pool(s)) {
        g_wl.dispatch_pending(s->dpy->wl_dpy, s->queue);
        if (d && d->swap_interval > 0 && s->frame_pending) {
            wait_frame_bounded_ms(s->dpy->wl_dpy, s->queue, 12);
        }

        int idx = s->buf_idx % 3;
        s->buf_idx = (idx + 1) % 3;
        lar_ahb_shm_magic_t hdr = {
            .magic0 = LAR_AHB_SHM_MAGIC0,
            .magic1 = LAR_AHB_SHM_MAGIC1,
            .token_id = rep.ahb_token,
            .width = rep.width,
            .height = rep.height,
            .generation = rep.generation,
            .flags = rep.flags,
        };
        memcpy(s->shm_mem + idx * 256, &hdr, sizeof(hdr));

        uint32_t sver = g_wl.get_version((struct wl_proxy *)s->surf_wrapper);
        if (sver < 1) sver = 1;
        g_wl.marshal_flags((struct wl_proxy *)s->surf_wrapper, WL_SURFACE_ATTACH, NULL, sver, 0,
                           s->wl_bufs[idx], 0, 0);
        g_wl.marshal_flags((struct wl_proxy *)s->surf_wrapper, WL_SURFACE_DAMAGE, NULL, sver, 0,
                           0, 0, (int32_t)rep.width, (int32_t)rep.height);
        if (d && d->swap_interval > 0 && !s->frame_cb) {
            struct wl_callback *cb = (struct wl_callback *)g_wl.marshal_flags(
                (struct wl_proxy *)s->surf_wrapper, WL_SURFACE_FRAME, g_wl.iface_callback, sver, 0, NULL);
            if (cb) {
                g_wl.set_queue((struct wl_proxy *)cb, s->queue);
                g_wl.add_listener((struct wl_proxy *)cb, (void (**)(void))g_cb_listener, s);
                s->frame_cb = cb;
                s->frame_pending = 1;
            }
        }
        g_wl.marshal_flags((struct wl_proxy *)s->surf_wrapper, WL_SURFACE_COMMIT, NULL, sver, 0);
        g_wl.flush(s->dpy->wl_dpy);
        if (s->win) {
            s->win->attached_width = (int)rep.width;
            s->win->attached_height = (int)rep.height;
        }
    }

    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n_rects) {
    (void)rects; (void)n_rects;
    return eglSwapBuffers(dpy, surface);
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffersWithDamageEXT(EGLDisplay dpy, EGLSurface surface, const EGLint *rects, EGLint n_rects) {
    (void)rects; (void)n_rects;
    return eglSwapBuffers(dpy, surface);
}

__attribute__((visibility("default")))
EGLBoolean eglSetDamageRegionKHR(EGLDisplay dpy, EGLSurface surface, EGLint *rects, EGLint n_rects) {
    (void)dpy; (void)surface; (void)rects; (void)n_rects;
    return EGL_TRUE;
}

/* ---------- EGL_KHR_image_base + EGL_KHR_gl_texture_2D_image (Firefox WebGL Zero-Copy!) ---------- */

__attribute__((visibility("default")))
EGLImageKHR eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx_in, EGLenum target, EGLClientBuffer buffer, const EGLint *attrib_list) {
    (void)dpy;
    if (target != EGL_GL_TEXTURE_2D_KHR) {
        set_egl_err(EGL_BAD_PARAMETER);
        return EGL_NO_IMAGE;
    }
    lar_egl_context_t *ctx = (lar_egl_context_t *)ctx_in;
    int32_t level = 0;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_GL_TEXTURE_LEVEL_KHR) level = attrib_list[i + 1];
        }
    }
    struct __attribute__((packed)) {
        uint64_t ctx_id;
        uint32_t tex_id;
        int32_t level;
    } req = {
        .ctx_id = ctx ? ctx->host_ctx_id : (g_cur_ctx ? g_cur_ctx->host_ctx_id : 0ULL),
        .tex_id = (uint32_t)(uintptr_t)buffer,
        .level = level,
    };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_CREATE_IMAGE_GL_TEX2D, &req, sizeof(req));
    if (!shm || shm->reply_u64 == 0) {
        set_egl_err(EGL_BAD_ALLOC);
        return EGL_NO_IMAGE;
    }
    set_egl_err(EGL_SUCCESS);
    return (EGLImageKHR)(uintptr_t)shm->reply_u64;
}

__attribute__((visibility("default")))
EGLImage eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target, EGLClientBuffer buffer, const EGLAttrib *attrib_list) {
    EGLint int_attrs[16];
    int n = 0;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE && n + 2 < 16; i += 2) {
            int_attrs[n++] = (EGLint)attrib_list[i];
            int_attrs[n++] = (EGLint)attrib_list[i + 1];
        }
    }
    int_attrs[n] = EGL_NONE;
    return (EGLImage)eglCreateImageKHR(dpy, ctx, target, buffer, int_attrs);
}

__attribute__((visibility("default")))
EGLBoolean eglDestroyImageKHR(EGLDisplay dpy, EGLImageKHR image) {
    (void)dpy;
    uint64_t id = (uint64_t)(uintptr_t)image;
    if (id) lar_ring_send_async(LAR_OP_EGL_DESTROY_IMAGE, &id, sizeof(id));
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroyImage(EGLDisplay dpy, EGLImage image) {
    return eglDestroyImageKHR(dpy, (EGLImageKHR)image);
}

/* ---------- EGL_KHR_fence_sync + EGL_KHR_wait_sync ---------- */

__attribute__((visibility("default")))
EGLSyncKHR eglCreateSyncKHR(EGLDisplay dpy, EGLenum type, const EGLint *attrib_list) {
    (void)dpy; (void)attrib_list;
    uint32_t t = (uint32_t)type;
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_CREATE_SYNC, &t, sizeof(t));
    if (!shm || shm->reply_u64 == 0) { set_egl_err(EGL_BAD_ALLOC); return EGL_NO_SYNC; }
    set_egl_err(EGL_SUCCESS);
    return (EGLSyncKHR)(uintptr_t)shm->reply_u64;
}

__attribute__((visibility("default")))
EGLSync eglCreateSync(EGLDisplay dpy, EGLenum type, const EGLAttrib *attrib_list) {
    (void)attrib_list;
    return (EGLSync)eglCreateSyncKHR(dpy, type, NULL);
}

__attribute__((visibility("default")))
EGLBoolean eglDestroySyncKHR(EGLDisplay dpy, EGLSyncKHR sync) {
    (void)dpy;
    uint64_t id = (uint64_t)(uintptr_t)sync;
    if (id) lar_ring_send_async(LAR_OP_EGL_DESTROY_SYNC, &id, sizeof(id));
    set_egl_err(EGL_SUCCESS);
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroySync(EGLDisplay dpy, EGLSync sync) {
    return eglDestroySyncKHR(dpy, (EGLSyncKHR)sync);
}

__attribute__((visibility("default")))
EGLint eglClientWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags, EGLTimeKHR timeout) {
    (void)dpy;
    struct __attribute__((packed)) {
        uint64_t id;
        int32_t flags;
        uint64_t timeout;
    } req = { (uint64_t)(uintptr_t)sync, flags, timeout };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_CLIENT_WAIT_SYNC, &req, sizeof(req));
    return shm ? (EGLint)shm->reply_u64 : EGL_CONDITION_SATISFIED_KHR;
}

__attribute__((visibility("default")))
EGLint eglClientWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout) {
    return eglClientWaitSyncKHR(dpy, (EGLSyncKHR)sync, flags, (EGLTimeKHR)timeout);
}

__attribute__((visibility("default")))
EGLint eglWaitSyncKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint flags) {
    (void)dpy;
    struct __attribute__((packed)) {
        uint64_t id;
        int32_t flags;
    } req = { (uint64_t)(uintptr_t)sync, flags };
    lar_ring_send_async(LAR_OP_EGL_WAIT_SYNC, &req, sizeof(req));
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags) {
    return (EGLBoolean)eglWaitSyncKHR(dpy, (EGLSyncKHR)sync, flags);
}

__attribute__((visibility("default")))
EGLBoolean eglGetSyncAttribKHR(EGLDisplay dpy, EGLSyncKHR sync, EGLint attribute, EGLint *value) {
    (void)dpy;
    if (!value) return EGL_FALSE;
    struct __attribute__((packed)) {
        uint64_t id;
        int32_t attr;
    } req = { (uint64_t)(uintptr_t)sync, attribute };
    lar_gles_shm_t *shm = lar_ring_call_sync(LAR_OP_EGL_GET_SYNC_ATTRIB, &req, sizeof(req));
    *value = shm ? (EGLint)shm->reply_u64 : EGL_SIGNALED_KHR;
    return EGL_TRUE;
}

__attribute__((visibility("default")))
EGLBoolean eglGetSyncAttrib(EGLDisplay dpy, EGLSync sync, EGLint attribute, EGLAttrib *value) {
    if (!value) return EGL_FALSE;
    EGLint v = 0;
    EGLBoolean ok = eglGetSyncAttribKHR(dpy, (EGLSyncKHR)sync, attribute, &v);
    *value = (EGLAttrib)v;
    return ok;
}

/* ---------- eglGetProcAddress ---------- */

typedef void *(*pfn_lar_gles_lookup_proc)(const char *);
static pfn_lar_gles_lookup_proc g_gles_lookup = NULL;

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname);

typedef struct {
    const char *name;
    __eglMustCastToProperFunctionPointerType fn;
} lar_egl_proc_t;

static const lar_egl_proc_t g_egl_procs[] = {
    { "eglGetError", (__eglMustCastToProperFunctionPointerType)eglGetError },
    { "eglGetDisplay", (__eglMustCastToProperFunctionPointerType)eglGetDisplay },
    { "eglGetPlatformDisplay", (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplay },
    { "eglGetPlatformDisplayEXT", (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplayEXT },
    { "eglInitialize", (__eglMustCastToProperFunctionPointerType)eglInitialize },
    { "eglTerminate", (__eglMustCastToProperFunctionPointerType)eglTerminate },
    { "eglQueryString", (__eglMustCastToProperFunctionPointerType)eglQueryString },
    { "eglGetConfigs", (__eglMustCastToProperFunctionPointerType)eglGetConfigs },
    { "eglChooseConfig", (__eglMustCastToProperFunctionPointerType)eglChooseConfig },
    { "eglGetConfigAttrib", (__eglMustCastToProperFunctionPointerType)eglGetConfigAttrib },
    { "eglCreateWindowSurface", (__eglMustCastToProperFunctionPointerType)eglCreateWindowSurface },
    { "eglCreatePlatformWindowSurface", (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurface },
    { "eglCreatePlatformWindowSurfaceEXT", (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurfaceEXT },
    { "eglCreatePbufferSurface", (__eglMustCastToProperFunctionPointerType)eglCreatePbufferSurface },
    { "eglCreatePbufferFromClientBuffer", (__eglMustCastToProperFunctionPointerType)eglCreatePbufferFromClientBuffer },
    { "eglCreatePixmapSurface", (__eglMustCastToProperFunctionPointerType)eglCreatePixmapSurface },
    { "eglCreatePlatformPixmapSurface", (__eglMustCastToProperFunctionPointerType)eglCreatePlatformPixmapSurface },
    { "eglDestroySurface", (__eglMustCastToProperFunctionPointerType)eglDestroySurface },
    { "eglQuerySurface", (__eglMustCastToProperFunctionPointerType)eglQuerySurface },
    { "eglSurfaceAttrib", (__eglMustCastToProperFunctionPointerType)eglSurfaceAttrib },
    { "eglBindTexImage", (__eglMustCastToProperFunctionPointerType)eglBindTexImage },
    { "eglReleaseTexImage", (__eglMustCastToProperFunctionPointerType)eglReleaseTexImage },
    { "eglCopyBuffers", (__eglMustCastToProperFunctionPointerType)eglCopyBuffers },
    { "eglBindAPI", (__eglMustCastToProperFunctionPointerType)eglBindAPI },
    { "eglQueryAPI", (__eglMustCastToProperFunctionPointerType)eglQueryAPI },
    { "eglWaitClient", (__eglMustCastToProperFunctionPointerType)eglWaitClient },
    { "eglWaitGL", (__eglMustCastToProperFunctionPointerType)eglWaitGL },
    { "eglWaitNative", (__eglMustCastToProperFunctionPointerType)eglWaitNative },
    { "eglCreateContext", (__eglMustCastToProperFunctionPointerType)eglCreateContext },
    { "eglDestroyContext", (__eglMustCastToProperFunctionPointerType)eglDestroyContext },
    { "eglMakeCurrent", (__eglMustCastToProperFunctionPointerType)eglMakeCurrent },
    { "eglGetCurrentContext", (__eglMustCastToProperFunctionPointerType)eglGetCurrentContext },
    { "eglGetCurrentSurface", (__eglMustCastToProperFunctionPointerType)eglGetCurrentSurface },
    { "eglGetCurrentDisplay", (__eglMustCastToProperFunctionPointerType)eglGetCurrentDisplay },
    { "eglQueryContext", (__eglMustCastToProperFunctionPointerType)eglQueryContext },
    { "eglReleaseThread", (__eglMustCastToProperFunctionPointerType)eglReleaseThread },
    { "eglSwapInterval", (__eglMustCastToProperFunctionPointerType)eglSwapInterval },
    { "eglSwapBuffers", (__eglMustCastToProperFunctionPointerType)eglSwapBuffers },
    { "eglSwapBuffersWithDamageKHR", (__eglMustCastToProperFunctionPointerType)eglSwapBuffersWithDamageKHR },
    { "eglSwapBuffersWithDamageEXT", (__eglMustCastToProperFunctionPointerType)eglSwapBuffersWithDamageEXT },
    { "eglSetDamageRegionKHR", (__eglMustCastToProperFunctionPointerType)eglSetDamageRegionKHR },
    { "eglCreateImageKHR", (__eglMustCastToProperFunctionPointerType)eglCreateImageKHR },
    { "eglCreateImage", (__eglMustCastToProperFunctionPointerType)eglCreateImage },
    { "eglDestroyImageKHR", (__eglMustCastToProperFunctionPointerType)eglDestroyImageKHR },
    { "eglDestroyImage", (__eglMustCastToProperFunctionPointerType)eglDestroyImage },
    { "eglCreateSyncKHR", (__eglMustCastToProperFunctionPointerType)eglCreateSyncKHR },
    { "eglCreateSync", (__eglMustCastToProperFunctionPointerType)eglCreateSync },
    { "eglDestroySyncKHR", (__eglMustCastToProperFunctionPointerType)eglDestroySyncKHR },
    { "eglDestroySync", (__eglMustCastToProperFunctionPointerType)eglDestroySync },
    { "eglClientWaitSyncKHR", (__eglMustCastToProperFunctionPointerType)eglClientWaitSyncKHR },
    { "eglClientWaitSync", (__eglMustCastToProperFunctionPointerType)eglClientWaitSync },
    { "eglWaitSyncKHR", (__eglMustCastToProperFunctionPointerType)eglWaitSyncKHR },
    { "eglWaitSync", (__eglMustCastToProperFunctionPointerType)eglWaitSync },
    { "eglGetSyncAttribKHR", (__eglMustCastToProperFunctionPointerType)eglGetSyncAttribKHR },
    { "eglGetSyncAttrib", (__eglMustCastToProperFunctionPointerType)eglGetSyncAttrib },
    { "eglQueryDisplayAttribEXT", (__eglMustCastToProperFunctionPointerType)eglQueryDisplayAttribEXT },
    { "eglQueryDeviceStringEXT", (__eglMustCastToProperFunctionPointerType)eglQueryDeviceStringEXT },
    { "eglQueryDeviceAttribEXT", (__eglMustCastToProperFunctionPointerType)eglQueryDeviceAttribEXT },
    { "eglQueryDevicesEXT", (__eglMustCastToProperFunctionPointerType)eglQueryDevicesEXT },
    { "eglGetProcAddress", (__eglMustCastToProperFunctionPointerType)eglGetProcAddress },
    { NULL, NULL }
};

__attribute__((visibility("default")))
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname) {
    if (!procname) return NULL;
    if (procname[0] == 'e' && procname[1] == 'g' && procname[2] == 'l') {
        for (size_t i = 0; g_egl_procs[i].name; i++) {
            if (strcmp(g_egl_procs[i].name, procname) == 0) return g_egl_procs[i].fn;
        }
        return NULL;
    }

    if (!g_gles_lookup) {
        void *h = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_GLOBAL);
        if (h) g_gles_lookup = (pfn_lar_gles_lookup_proc)dlsym(h, "lar_gles_lookup_proc");
    }
    if (g_gles_lookup) {
        void *fn = g_gles_lookup(procname);
        if (fn) return (__eglMustCastToProperFunctionPointerType)fn;
    }
    return (__eglMustCastToProperFunctionPointerType)dlsym(RTLD_DEFAULT, procname);
}
