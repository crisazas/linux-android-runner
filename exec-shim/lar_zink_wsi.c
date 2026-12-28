/*
 * liblar_zink_wsi.so — Universal Mesa Zink Wayland WSI presentation bridge for Android KGSL.
 *
 * On Android devices without a kernel DRM GPU render node (e.g. Qualcomm Adreno KGSL
 * `/dev/kgsl-3d0`), Mesa 26.x's `libEGL_mesa` falls back from `dri2_initialize_wayland_drm`
 * to `dri2_initialize_wayland_swrast` (`drisw` + `wl_shm`). While Turnip + Zink renders
 * OpenGL 4.6 / OpenGL ES 3.2 frames pixel-perfectly on the GPU into FBO 0, Mesa's `drisw`
 * `eglSwapBuffers` leaves the Wayland `wl_shm` buffer all zeros.
 *
 * This lightweight preload shim intercepts Wayland EGL window swaps (both direct PLT links
 * and `dlopen`/`dlsym`/`eglGetProcAddress` lookups used by Gecko/Firefox, GTK, Qt, SDL)
 * ONLY when the active GL renderer is Mesa Zink (`"zink"`). It reads back FBO 0 directly
 * into a double-buffered `WL_SHM_FORMAT_ABGR8888`/`XBGR8888` pool (matching OpenGL's native
 * `GL_RGBA` byte order with zero channel swizzling), and tags `wl_surface` v2+ surfaces with
 * `WL_OUTPUT_TRANSFORM_FLIPPED_180` so the compositor performs the vertical flip on the GPU
 * at zero CPU cost (falling back to an in-place row flip for legacy `wl_surface` v1 clients).
 *
 * Non-Zink apps, CLI tools, and native Vulkan apps (`mpv`) incur zero overhead.
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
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
#  define MFD_CLOEXEC 0x0001U
#endif

/* Minimal EGL / GL / Wayland ABI constants (header-free for clean cross-compilation). */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLSurface;
typedef void *EGLContext;
typedef void *EGLNativeDisplayType;
typedef void *EGLNativeWindowType;
typedef int32_t EGLint;
typedef unsigned int EGLenum;
typedef unsigned int EGLBoolean;
typedef intptr_t EGLAttrib;

#define EGL_FALSE 0
#define EGL_TRUE 1
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_ALPHA_SIZE 0x3021
#define EGL_HEIGHT 0x3056
#define EGL_WIDTH 0x3057
#define EGL_DRAW 0x3059
#define EGL_PLATFORM_WAYLAND_KHR 0x31D8

#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_RGBA 0x1908
#define GL_UNSIGNED_BYTE 0x1401
#define GL_PACK_ROW_LENGTH 0x0D02
#define GL_PACK_SKIP_ROWS 0x0D03
#define GL_PACK_SKIP_PIXELS 0x0D04
#define GL_PACK_ALIGNMENT 0x0D05
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING 0x88ED
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA

/* Wayland core protocol constants */
#define WL_MARSHAL_FLAG_DESTROY (1U << 0)
#define WL_DISPLAY_GET_REGISTRY 1
#define WL_REGISTRY_BIND 0
#define WL_SHM_CREATE_POOL 0
#define WL_SHM_POOL_CREATE_BUFFER 0
#define WL_SHM_POOL_DESTROY 1
#define WL_BUFFER_DESTROY 0
#define WL_SURFACE_ATTACH 1
#define WL_SURFACE_DAMAGE 2
#define WL_SURFACE_FRAME 3
#define WL_SURFACE_COMMIT 6
#define WL_SURFACE_SET_BUFFER_TRANSFORM 7
#define WL_SURFACE_DAMAGE_BUFFER 9

#define WL_OUTPUT_TRANSFORM_FLIPPED_180 6
#define WL_SHM_FORMAT_ABGR8888 0x34324241U /* 'AB24' -> [R, G, B, A] */
#define WL_SHM_FORMAT_XBGR8888 0x34324258U /* 'XB24' -> [R, G, B, X] */

struct wl_display;
struct wl_surface;
struct wl_egl_window;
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

/* Real dlsym pointer (initialized in constructor via dlvsym so dlsym hook never recurses). */
typedef void *(*pfn_dlsym)(void *, const char *);
static pfn_dlsym g_real_dlsym = NULL;
static int g_debug = -1;

static int wsi_debug_enabled(void) {
    if (g_debug < 0) {
        const char *v = getenv("LAR_ZINK_WSI_DEBUG");
        g_debug = (v && v[0] == '1') ? 1 : 0;
    }
    return g_debug;
}

static void wsi_log(const char *fmt, ...) {
    if (!wsi_debug_enabled()) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[lar-zink-wsi] ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static void init_real_dlsym(void) {
    if (g_real_dlsym) return;
    g_real_dlsym = (pfn_dlsym)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
    if (!g_real_dlsym) {
        g_real_dlsym = (pfn_dlsym)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
    }
    if (!g_real_dlsym) {
        g_real_dlsym = (pfn_dlsym)dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
    }
}

__attribute__((constructor))
static void lar_zink_wsi_ctor(void) {
    init_real_dlsym();
}

static inline void *raw_dlsym(void *handle, const char *symbol) {
    if (!g_real_dlsym) init_real_dlsym();
    return g_real_dlsym ? g_real_dlsym(handle, symbol) : NULL;
}

/* Wayland client runtime symbols (resolved lazily from loaded libwayland-client.so.0) */
typedef int (*pfn_wl_display_get_fd)(struct wl_display *);
typedef struct wl_event_queue *(*pfn_wl_display_create_queue)(struct wl_display *);
typedef void (*pfn_wl_event_queue_destroy)(struct wl_event_queue *);
typedef int (*pfn_wl_display_roundtrip_queue)(struct wl_display *, struct wl_event_queue *);
typedef int (*pfn_wl_display_dispatch_queue_pending)(struct wl_display *, struct wl_event_queue *);
typedef int (*pfn_wl_display_prepare_read_queue)(struct wl_display *, struct wl_event_queue *);
typedef void (*pfn_wl_display_cancel_read)(struct wl_display *);
typedef int (*pfn_wl_display_read_events)(struct wl_display *);
typedef int (*pfn_wl_display_flush)(struct wl_display *);
typedef void *(*pfn_wl_proxy_create_wrapper)(void *);
typedef void (*pfn_wl_proxy_wrapper_destroy)(void *);
typedef void (*pfn_wl_proxy_set_queue)(struct wl_proxy *, struct wl_event_queue *);
typedef int (*pfn_wl_proxy_add_listener)(struct wl_proxy *, void (**)(void), void *);
typedef uint32_t (*pfn_wl_proxy_get_version)(struct wl_proxy *);
typedef void (*pfn_wl_proxy_destroy)(struct wl_proxy *);
typedef struct wl_proxy *(*pfn_wl_proxy_marshal_flags)(
    struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, uint32_t, ...);

static struct {
    int resolved;
    int ok;
    pfn_wl_display_get_fd get_fd;
    pfn_wl_display_create_queue create_queue;
    pfn_wl_event_queue_destroy destroy_queue;
    pfn_wl_display_roundtrip_queue roundtrip_queue;
    pfn_wl_display_dispatch_queue_pending dispatch_pending;
    pfn_wl_display_prepare_read_queue prepare_read_queue;
    pfn_wl_display_cancel_read cancel_read;
    pfn_wl_display_read_events read_events;
    pfn_wl_display_flush flush;
    pfn_wl_proxy_create_wrapper create_wrapper;
    pfn_wl_proxy_wrapper_destroy wrapper_destroy;
    pfn_wl_proxy_set_queue set_queue;
    pfn_wl_proxy_add_listener add_listener;
    pfn_wl_proxy_get_version get_version;
    pfn_wl_proxy_destroy proxy_destroy;
    pfn_wl_proxy_marshal_flags marshal_flags;
    const struct wl_interface *iface_registry;
    const struct wl_interface *iface_shm;
    const struct wl_interface *iface_shm_pool;
    const struct wl_interface *iface_buffer;
    const struct wl_interface *iface_callback;
} g_wl;

static int ensure_wl_syms(void) {
    if (g_wl.resolved) return g_wl.ok;
    g_wl.resolved = 1;
    void *h = dlopen("libwayland-client.so.0", RTLD_LAZY | RTLD_NOLOAD);
    if (!h) h = RTLD_DEFAULT;

#define LOAD_WL(field, sym) do { \
    g_wl.field = raw_dlsym(h, sym); \
    if (!g_wl.field) g_wl.field = raw_dlsym(RTLD_DEFAULT, sym); \
    if (!g_wl.field) return 0; \
} while (0)

    LOAD_WL(get_fd, "wl_display_get_fd");
    LOAD_WL(create_queue, "wl_display_create_queue");
    LOAD_WL(destroy_queue, "wl_event_queue_destroy");
    LOAD_WL(roundtrip_queue, "wl_display_roundtrip_queue");
    LOAD_WL(dispatch_pending, "wl_display_dispatch_queue_pending");
    LOAD_WL(prepare_read_queue, "wl_display_prepare_read_queue");
    LOAD_WL(cancel_read, "wl_display_cancel_read");
    LOAD_WL(read_events, "wl_display_read_events");
    LOAD_WL(flush, "wl_display_flush");
    LOAD_WL(create_wrapper, "wl_proxy_create_wrapper");
    LOAD_WL(wrapper_destroy, "wl_proxy_wrapper_destroy");
    LOAD_WL(set_queue, "wl_proxy_set_queue");
    LOAD_WL(add_listener, "wl_proxy_add_listener");
    LOAD_WL(get_version, "wl_proxy_get_version");
    LOAD_WL(proxy_destroy, "wl_proxy_destroy");
    LOAD_WL(marshal_flags, "wl_proxy_marshal_flags");
    LOAD_WL(iface_registry, "wl_registry_interface");
    LOAD_WL(iface_shm, "wl_shm_interface");
    LOAD_WL(iface_shm_pool, "wl_shm_pool_interface");
    LOAD_WL(iface_buffer, "wl_buffer_interface");
    LOAD_WL(iface_callback, "wl_callback_interface");
#undef LOAD_WL

    g_wl.ok = 1;
    return 1;
}

/* EGL & GL function pointers */
typedef struct wl_egl_window *(*pfn_wl_egl_window_create)(struct wl_surface *, int, int);
typedef void (*pfn_wl_egl_window_resize)(struct wl_egl_window *, int, int, int, int);
typedef void (*pfn_wl_egl_window_destroy)(struct wl_egl_window *);

typedef EGLDisplay (*pfn_eglGetDisplay)(EGLNativeDisplayType);
typedef EGLDisplay (*pfn_eglGetPlatformDisplay)(EGLenum, void *, const EGLAttrib *);
typedef EGLDisplay (*pfn_eglGetPlatformDisplayEXT)(EGLenum, void *, const EGLint *);
typedef EGLSurface (*pfn_eglCreateWindowSurface)(EGLDisplay, EGLConfig, EGLNativeWindowType, const EGLint *);
typedef EGLSurface (*pfn_eglCreatePlatformWindowSurface)(EGLDisplay, EGLConfig, void *, const EGLAttrib *);
typedef EGLSurface (*pfn_eglCreatePlatformWindowSurfaceEXT)(EGLDisplay, EGLConfig, void *, const EGLint *);
typedef EGLBoolean (*pfn_eglDestroySurface)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*pfn_eglSwapInterval)(EGLDisplay, EGLint);
typedef EGLBoolean (*pfn_eglSwapBuffers)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*pfn_eglSwapBuffersWithDamage)(EGLDisplay, EGLSurface, const EGLint *, EGLint);
typedef EGLBoolean (*pfn_eglSetDamageRegionKHR)(EGLDisplay, EGLSurface, EGLint *, EGLint);
typedef EGLBoolean (*pfn_eglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint *);
typedef EGLBoolean (*pfn_eglGetConfigAttrib)(EGLDisplay, EGLConfig, EGLint, EGLint *);
typedef EGLSurface (*pfn_eglGetCurrentSurface)(EGLint);
typedef void *(*pfn_eglGetProcAddress)(const char *);

typedef const unsigned char *(*pfn_glGetString)(unsigned int);
typedef void (*pfn_glGetIntegerv)(unsigned int, int *);
typedef void (*pfn_glBindFramebuffer)(unsigned int, unsigned int);
typedef void (*pfn_glBindBuffer)(unsigned int, unsigned int);
typedef void (*pfn_glPixelStorei)(unsigned int, int);
typedef void (*pfn_glReadPixels)(int, int, int, int, unsigned int, unsigned int, void *);

static pfn_wl_egl_window_create real_wl_egl_window_create;
static pfn_wl_egl_window_resize real_wl_egl_window_resize;
static pfn_wl_egl_window_destroy real_wl_egl_window_destroy;

static pfn_eglGetDisplay real_eglGetDisplay;
static pfn_eglGetPlatformDisplay real_eglGetPlatformDisplay;
static pfn_eglGetPlatformDisplayEXT real_eglGetPlatformDisplayEXT;
static pfn_eglCreateWindowSurface real_eglCreateWindowSurface;
static pfn_eglCreatePlatformWindowSurface real_eglCreatePlatformWindowSurface;
static pfn_eglCreatePlatformWindowSurfaceEXT real_eglCreatePlatformWindowSurfaceEXT;
static pfn_eglDestroySurface real_eglDestroySurface;
static pfn_eglSwapInterval real_eglSwapInterval;
static pfn_eglSwapBuffers real_eglSwapBuffers;
static pfn_eglSwapBuffersWithDamage real_eglSwapBuffersWithDamageKHR;
static pfn_eglSwapBuffersWithDamage real_eglSwapBuffersWithDamageEXT;
static pfn_eglSetDamageRegionKHR real_eglSetDamageRegionKHR;
static pfn_eglQuerySurface real_eglQuerySurface;
static pfn_eglGetConfigAttrib real_eglGetConfigAttrib;
static pfn_eglGetCurrentSurface real_eglGetCurrentSurface;
static pfn_eglGetProcAddress real_eglGetProcAddress;

static pfn_glGetString real_glGetString;
static pfn_glGetIntegerv real_glGetIntegerv;
static pfn_glBindFramebuffer real_glBindFramebuffer;
static pfn_glBindBuffer real_glBindBuffer;
static pfn_glPixelStorei real_glPixelStorei;
static pfn_glReadPixels real_glReadPixels;

static void capture_egl_helpers_from_handle(void *h) {
    if (!h) return;
    if (!real_eglGetDisplay) real_eglGetDisplay = raw_dlsym(h, "eglGetDisplay");
    if (!real_eglGetPlatformDisplay) real_eglGetPlatformDisplay = raw_dlsym(h, "eglGetPlatformDisplay");
    if (!real_eglGetPlatformDisplayEXT) real_eglGetPlatformDisplayEXT = raw_dlsym(h, "eglGetPlatformDisplayEXT");
    if (!real_eglCreateWindowSurface) real_eglCreateWindowSurface = raw_dlsym(h, "eglCreateWindowSurface");
    if (!real_eglCreatePlatformWindowSurface) real_eglCreatePlatformWindowSurface = raw_dlsym(h, "eglCreatePlatformWindowSurface");
    if (!real_eglCreatePlatformWindowSurfaceEXT) real_eglCreatePlatformWindowSurfaceEXT = raw_dlsym(h, "eglCreatePlatformWindowSurfaceEXT");
    if (!real_eglDestroySurface) real_eglDestroySurface = raw_dlsym(h, "eglDestroySurface");
    if (!real_eglSwapInterval) real_eglSwapInterval = raw_dlsym(h, "eglSwapInterval");
    if (!real_eglSwapBuffers) real_eglSwapBuffers = raw_dlsym(h, "eglSwapBuffers");
    if (!real_eglQuerySurface) real_eglQuerySurface = raw_dlsym(h, "eglQuerySurface");
    if (!real_eglGetConfigAttrib) real_eglGetConfigAttrib = raw_dlsym(h, "eglGetConfigAttrib");
    if (!real_eglGetCurrentSurface) real_eglGetCurrentSurface = raw_dlsym(h, "eglGetCurrentSurface");
    if (!real_eglGetProcAddress) real_eglGetProcAddress = raw_dlsym(h, "eglGetProcAddress");
}

static void ensure_egl_syms(void) {
    if (!real_eglSwapBuffers || !real_eglGetProcAddress) {
        capture_egl_helpers_from_handle(RTLD_NEXT);
        if (!real_eglSwapBuffers || !real_eglGetProcAddress) {
            void *h = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
            if (!h) h = dlopen("libEGL.so", RTLD_LAZY | RTLD_NOLOAD);
            if (h) capture_egl_helpers_from_handle(h);
        }
    }
    if (real_eglGetProcAddress) {
        if (!real_eglGetPlatformDisplayEXT) {
            real_eglGetPlatformDisplayEXT =
                (pfn_eglGetPlatformDisplayEXT)real_eglGetProcAddress("eglGetPlatformDisplayEXT");
        }
        if (!real_eglCreatePlatformWindowSurfaceEXT) {
            real_eglCreatePlatformWindowSurfaceEXT =
                (pfn_eglCreatePlatformWindowSurfaceEXT)real_eglGetProcAddress("eglCreatePlatformWindowSurfaceEXT");
        }
        if (!real_eglSwapBuffersWithDamageKHR) {
            real_eglSwapBuffersWithDamageKHR =
                (pfn_eglSwapBuffersWithDamage)real_eglGetProcAddress("eglSwapBuffersWithDamageKHR");
        }
        if (!real_eglSwapBuffersWithDamageEXT) {
            real_eglSwapBuffersWithDamageEXT =
                (pfn_eglSwapBuffersWithDamage)real_eglGetProcAddress("eglSwapBuffersWithDamageEXT");
        }
        if (!real_eglSetDamageRegionKHR) {
            real_eglSetDamageRegionKHR =
                (pfn_eglSetDamageRegionKHR)real_eglGetProcAddress("eglSetDamageRegionKHR");
        }
    }
}

static void ensure_wl_egl_syms(void) {
    if (real_wl_egl_window_create && real_wl_egl_window_resize && real_wl_egl_window_destroy) return;
    if (!real_wl_egl_window_create) real_wl_egl_window_create = raw_dlsym(RTLD_NEXT, "wl_egl_window_create");
    if (!real_wl_egl_window_resize) real_wl_egl_window_resize = raw_dlsym(RTLD_NEXT, "wl_egl_window_resize");
    if (!real_wl_egl_window_destroy) real_wl_egl_window_destroy = raw_dlsym(RTLD_NEXT, "wl_egl_window_destroy");
    if (!real_wl_egl_window_create || !real_wl_egl_window_resize || !real_wl_egl_window_destroy) {
        void *h = dlopen("libwayland-egl.so.1", RTLD_LAZY | RTLD_NOLOAD);
        if (!h) h = dlopen("libwayland-egl.so", RTLD_LAZY | RTLD_NOLOAD);
        if (h) {
            if (!real_wl_egl_window_create) real_wl_egl_window_create = raw_dlsym(h, "wl_egl_window_create");
            if (!real_wl_egl_window_resize) real_wl_egl_window_resize = raw_dlsym(h, "wl_egl_window_resize");
            if (!real_wl_egl_window_destroy) real_wl_egl_window_destroy = raw_dlsym(h, "wl_egl_window_destroy");
        }
    }
}

static int ensure_gl_syms(void) {
    if (real_glGetString && real_glGetIntegerv && real_glReadPixels) return 1;
    if (real_eglGetProcAddress) {
        if (!real_glGetString) real_glGetString = (pfn_glGetString)real_eglGetProcAddress("glGetString");
        if (!real_glGetIntegerv) real_glGetIntegerv = (pfn_glGetIntegerv)real_eglGetProcAddress("glGetIntegerv");
        if (!real_glBindFramebuffer) real_glBindFramebuffer = (pfn_glBindFramebuffer)real_eglGetProcAddress("glBindFramebuffer");
        if (!real_glBindBuffer) real_glBindBuffer = (pfn_glBindBuffer)real_eglGetProcAddress("glBindBuffer");
        if (!real_glPixelStorei) real_glPixelStorei = (pfn_glPixelStorei)real_eglGetProcAddress("glPixelStorei");
        if (!real_glReadPixels) real_glReadPixels = (pfn_glReadPixels)real_eglGetProcAddress("glReadPixels");
    }
    const char *gl_libs[] = { NULL, "libGLESv2.so.2", "libGL.so.1", "libOpenGL.so.0" };
    for (size_t i = 0; i < sizeof(gl_libs) / sizeof(gl_libs[0]); i++) {
        if (real_glGetString && real_glGetIntegerv && real_glReadPixels &&
            real_glBindFramebuffer && real_glBindBuffer && real_glPixelStorei) {
            break;
        }
        void *h = gl_libs[i] ? dlopen(gl_libs[i], RTLD_LAZY | RTLD_NOLOAD) : RTLD_DEFAULT;
        if (!h && gl_libs[i]) continue;
        if (!real_glGetString) real_glGetString = raw_dlsym(h, "glGetString");
        if (!real_glGetIntegerv) real_glGetIntegerv = raw_dlsym(h, "glGetIntegerv");
        if (!real_glBindFramebuffer) real_glBindFramebuffer = raw_dlsym(h, "glBindFramebuffer");
        if (!real_glBindBuffer) real_glBindBuffer = raw_dlsym(h, "glBindBuffer");
        if (!real_glPixelStorei) real_glPixelStorei = raw_dlsym(h, "glPixelStorei");
        if (!real_glReadPixels) real_glReadPixels = raw_dlsym(h, "glReadPixels");
    }
    return real_glGetString && real_glGetIntegerv && real_glReadPixels;
}

/* Tracking tables */
#define MAX_DISPLAYS 16
#define MAX_WINDOWS 64
#define MAX_SURFACES 64

typedef struct {
    EGLDisplay egl_dpy;
    struct wl_display *wl_dpy;
    int swap_interval;
} DisplayEntry;

typedef struct {
    struct wl_egl_window *win;
    struct wl_surface *wl_surf;
    int width;
    int height;
} WindowEntry;

typedef struct {
    struct wl_buffer *buffer;
    void *data;
    size_t size;
    int width;
    int height;
    int busy;
} ShmSlot;

typedef struct {
    EGLSurface egl_surf;
    EGLDisplay egl_dpy;
    struct wl_egl_window *win;
    struct wl_surface *wl_surf;
    struct wl_display *wl_dpy;
    uint32_t shm_format;

    struct wl_event_queue *queue;
    struct wl_surface *surf_wrapper;
    struct wl_shm *shm;
    struct wl_callback *frame_cb;
    int frame_pending;

    ShmSlot slots[2];
    int next_slot;
    int is_zink; /* -1 = unknown, 0 = not zink, 1 = zink */
    int resize_skips;
    uint64_t frames_presented;
} SurfaceEntry;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static DisplayEntry g_displays[MAX_DISPLAYS];
static WindowEntry g_windows[MAX_WINDOWS];
static SurfaceEntry g_surfaces[MAX_SURFACES];

/* Wayland listeners */
static void on_registry_global(
    void *data,
    struct wl_registry *reg,
    uint32_t name,
    const char *interface,
    uint32_t version
) {
    SurfaceEntry *s = (SurfaceEntry *)data;
    if (!s->shm && strcmp(interface, "wl_shm") == 0) {
        uint32_t v = version >= 1 ? 1 : version;
        s->shm = (struct wl_shm *)g_wl.marshal_flags(
            (struct wl_proxy *)reg,
            WL_REGISTRY_BIND,
            g_wl.iface_shm,
            v,
            0,
            name,
            g_wl.iface_shm->name,
            v,
            NULL
        );
    }
}

static void on_registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    (void)name;
}

static void (*const g_registry_listener[2])(void) = {
    (void (*)(void))on_registry_global,
    (void (*)(void))on_registry_global_remove,
};

static void on_buffer_release(void *data, struct wl_buffer *buf) {
    (void)buf;
    ShmSlot *slot = (ShmSlot *)data;
    slot->busy = 0;
}

static void (*const g_buffer_listener[1])(void) = {
    (void (*)(void))on_buffer_release,
};

static void on_frame_done(void *data, struct wl_callback *cb, uint32_t time_ms) {
    (void)time_ms;
    SurfaceEntry *s = (SurfaceEntry *)data;
    if (s->frame_cb == cb) {
        s->frame_cb = NULL;
    }
    s->frame_pending = 0;
    g_wl.proxy_destroy((struct wl_proxy *)cb);
}

static void (*const g_callback_listener[1])(void) = {
    (void (*)(void))on_frame_done,
};

static int create_shm_fd(size_t size) {
    int fd = -1;
#ifdef SYS_memfd_create
    fd = (int)syscall(SYS_memfd_create, "lar-zink-wsi", MFD_CLOEXEC);
#endif
    if (fd < 0) {
        char tmpl[] = "/tmp/lar-zink-wsi-XXXXXX";
        fd = mkostemp(tmpl, O_CLOEXEC);
        if (fd >= 0) unlink(tmpl);
    }
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)size) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void destroy_shm_slot(ShmSlot *slot) {
    if (slot->buffer) {
        g_wl.marshal_flags(
            (struct wl_proxy *)slot->buffer,
            WL_BUFFER_DESTROY,
            NULL,
            g_wl.get_version((struct wl_proxy *)slot->buffer),
            WL_MARSHAL_FLAG_DESTROY
        );
        slot->buffer = NULL;
    }
    if (slot->data && slot->size > 0) {
        munmap(slot->data, slot->size);
    }
    slot->data = NULL;
    slot->size = 0;
    slot->width = 0;
    slot->height = 0;
    slot->busy = 0;
}

static int ensure_shm_slot(SurfaceEntry *s, ShmSlot *slot, int w, int h) {
    if (slot->buffer && slot->width == w && slot->height == h) {
        return 1;
    }
    destroy_shm_slot(slot);
    if (!s->shm || w <= 0 || h <= 0) return 0;

    int stride = w * 4;
    size_t size = (size_t)stride * (size_t)h;
    int fd = create_shm_fd(size);
    if (fd < 0) return 0;

    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return 0;
    }

    struct wl_shm_pool *pool = (struct wl_shm_pool *)g_wl.marshal_flags(
        (struct wl_proxy *)s->shm,
        WL_SHM_CREATE_POOL,
        g_wl.iface_shm_pool,
        g_wl.get_version((struct wl_proxy *)s->shm),
        0,
        NULL,
        fd,
        (int32_t)size
    );
    close(fd);
    if (!pool) {
        munmap(ptr, size);
        return 0;
    }

    struct wl_buffer *buf = (struct wl_buffer *)g_wl.marshal_flags(
        (struct wl_proxy *)pool,
        WL_SHM_POOL_CREATE_BUFFER,
        g_wl.iface_buffer,
        g_wl.get_version((struct wl_proxy *)pool),
        0,
        NULL,
        0,
        w,
        h,
        stride,
        s->shm_format
    );
    g_wl.marshal_flags(
        (struct wl_proxy *)pool,
        WL_SHM_POOL_DESTROY,
        NULL,
        g_wl.get_version((struct wl_proxy *)pool),
        WL_MARSHAL_FLAG_DESTROY
    );
    if (!buf) {
        munmap(ptr, size);
        return 0;
    }

    g_wl.set_queue((struct wl_proxy *)buf, s->queue);
    g_wl.add_listener((struct wl_proxy *)buf, (void (**)(void))g_buffer_listener, slot);

    slot->buffer = buf;
    slot->data = ptr;
    slot->size = size;
    slot->width = w;
    slot->height = h;
    slot->busy = 0;
    return 1;
}

static int ensure_surface_wayland(SurfaceEntry *s) {
    if (s->shm && s->surf_wrapper && s->queue) return 1;
    if (!s->wl_dpy || !s->wl_surf) return 0;
    if (!ensure_wl_syms()) return 0;

    if (!s->queue) {
        s->queue = g_wl.create_queue(s->wl_dpy);
        if (!s->queue) return 0;
    }
    if (!s->surf_wrapper) {
        s->surf_wrapper = (struct wl_surface *)g_wl.create_wrapper(s->wl_surf);
        if (!s->surf_wrapper) return 0;
        g_wl.set_queue((struct wl_proxy *)s->surf_wrapper, s->queue);
    }
    if (!s->shm) {
        struct wl_display *dpy_wrapper = (struct wl_display *)g_wl.create_wrapper(s->wl_dpy);
        if (!dpy_wrapper) return 0;
        g_wl.set_queue((struct wl_proxy *)dpy_wrapper, s->queue);
        struct wl_registry *reg = (struct wl_registry *)g_wl.marshal_flags(
            (struct wl_proxy *)dpy_wrapper,
            WL_DISPLAY_GET_REGISTRY,
            g_wl.iface_registry,
            1,
            0,
            NULL
        );
        if (reg) {
            g_wl.set_queue((struct wl_proxy *)reg, s->queue);
            g_wl.add_listener((struct wl_proxy *)reg, (void (**)(void))g_registry_listener, s);
            g_wl.roundtrip_queue(s->wl_dpy, s->queue);
            g_wl.proxy_destroy((struct wl_proxy *)reg);
        }
        g_wl.wrapper_destroy(dpy_wrapper);
        if (s->shm) {
            g_wl.set_queue((struct wl_proxy *)s->shm, s->queue);
        }
    }
    return s->shm != NULL;
}

static void wait_queue_bounded_ms(struct wl_display *dpy, struct wl_event_queue *queue, int timeout_ms) {
    while (g_wl.prepare_read_queue(dpy, queue) != 0) {
        g_wl.dispatch_pending(dpy, queue);
    }
    g_wl.flush(dpy);
    struct pollfd pfd;
    pfd.fd = g_wl.get_fd(dpy);
    pfd.events = POLLIN;
    pfd.revents = 0;
    int r = poll(&pfd, 1, timeout_ms);
    if (r > 0 && (pfd.revents & POLLIN)) {
        g_wl.read_events(dpy);
        g_wl.dispatch_pending(dpy, queue);
    } else {
        g_wl.cancel_read(dpy);
    }
}

static void flip_rows_inplace(uint8_t *buf, int width, int height) {
    if (height <= 1 || width <= 0) return;
    size_t stride = (size_t)width * 4U;
    uint8_t stack_tmp[4096];
    uint8_t *tmp = stride <= sizeof(stack_tmp) ? stack_tmp : (uint8_t *)malloc(stride);
    if (!tmp) return;
    for (int y = 0; y < height / 2; y++) {
        uint8_t *top = buf + (size_t)y * stride;
        uint8_t *bot = buf + (size_t)(height - 1 - y) * stride;
        memcpy(tmp, top, stride);
        memcpy(top, bot, stride);
        memcpy(bot, tmp, stride);
    }
    if (tmp != stack_tmp) free(tmp);
}

static void cleanup_surface_entry(SurfaceEntry *s) {
    if (g_wl.ok) {
        destroy_shm_slot(&s->slots[0]);
        destroy_shm_slot(&s->slots[1]);
        if (s->frame_cb) {
            g_wl.proxy_destroy((struct wl_proxy *)s->frame_cb);
            s->frame_cb = NULL;
        }
        if (s->shm) {
            g_wl.proxy_destroy((struct wl_proxy *)s->shm);
            s->shm = NULL;
        }
        if (s->surf_wrapper) {
            g_wl.wrapper_destroy(s->surf_wrapper);
            s->surf_wrapper = NULL;
        }
        if (s->queue) {
            g_wl.destroy_queue(s->queue);
            s->queue = NULL;
        }
    }
    memset(s, 0, sizeof(*s));
}

static void register_display(EGLDisplay egl_dpy, struct wl_display *wl_dpy) {
    if (!egl_dpy || !wl_dpy) return;
    wsi_log("register_display egl=%p wl=%p", egl_dpy, (void *)wl_dpy);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DISPLAYS; i++) {
        if (g_displays[i].egl_dpy == egl_dpy) {
            g_displays[i].wl_dpy = wl_dpy;
            pthread_mutex_unlock(&g_lock);
            return;
        }
    }
    for (int i = 0; i < MAX_DISPLAYS; i++) {
        if (!g_displays[i].egl_dpy) {
            g_displays[i].egl_dpy = egl_dpy;
            g_displays[i].wl_dpy = wl_dpy;
            g_displays[i].swap_interval = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static struct wl_display *lookup_wl_display(EGLDisplay egl_dpy, int *out_swap_interval) {
    struct wl_display *res = NULL;
    int interval = 1;
    for (int i = 0; i < MAX_DISPLAYS; i++) {
        if (g_displays[i].egl_dpy == egl_dpy) {
            res = g_displays[i].wl_dpy;
            interval = g_displays[i].swap_interval;
            break;
        }
    }
    if (out_swap_interval) *out_swap_interval = interval;
    return res;
}

static void register_window_surface(
    EGLDisplay dpy,
    EGLConfig cfg,
    struct wl_egl_window *win,
    EGLSurface surf
) {
    if (!surf || !win) return;
    uint32_t fmt = WL_SHM_FORMAT_XBGR8888;
    if (real_eglGetConfigAttrib) {
        EGLint alpha_bits = 0;
        if (real_eglGetConfigAttrib(dpy, cfg, EGL_ALPHA_SIZE, &alpha_bits) && alpha_bits > 0) {
            fmt = WL_SHM_FORMAT_ABGR8888;
        }
    }

    pthread_mutex_lock(&g_lock);
    struct wl_surface *wl_surf = NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_windows[i].win == win) {
            wl_surf = g_windows[i].wl_surf;
            break;
        }
    }
    struct wl_display *wl_dpy = lookup_wl_display(dpy, NULL);
    wsi_log("register_window_surface surf=%p dpy=%p win=%p wl_surf=%p wl_dpy=%p fmt=0x%x",
            surf, dpy, (void *)win, (void *)wl_surf, (void *)wl_dpy, fmt);
    if (wl_surf && wl_dpy) {
        SurfaceEntry *slot = NULL;
        for (int i = 0; i < MAX_SURFACES; i++) {
            if (g_surfaces[i].egl_surf == surf) {
                cleanup_surface_entry(&g_surfaces[i]);
                slot = &g_surfaces[i];
                break;
            }
        }
        if (!slot) {
            for (int i = 0; i < MAX_SURFACES; i++) {
                if (!g_surfaces[i].egl_surf) {
                    slot = &g_surfaces[i];
                    break;
                }
            }
        }
        if (slot) {
            slot->egl_surf = surf;
            slot->egl_dpy = dpy;
            slot->win = win;
            slot->wl_surf = wl_surf;
            slot->wl_dpy = wl_dpy;
            slot->shm_format = fmt;
            slot->is_zink = -1;
            slot->resize_skips = 0;
            slot->frames_presented = 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static EGLBoolean swap_impl(
    EGLDisplay dpy,
    EGLSurface surf,
    const EGLint *rects,
    EGLint n_rects,
    pfn_eglSwapBuffersWithDamage fallback_dmg
) {
    ensure_egl_syms();
    if (!real_eglSwapBuffers) return EGL_FALSE;

    /* Fast check: is this a tracked Wayland window surface? */
    pthread_mutex_lock(&g_lock);
    SurfaceEntry *s = NULL;
    int win_w = 0, win_h = 0;
    int swap_interval = 1;
    for (int i = 0; i < MAX_SURFACES; i++) {
        if (g_surfaces[i].egl_surf == surf) {
            s = &g_surfaces[i];
            break;
        }
    }
    if (!s) {
        pthread_mutex_unlock(&g_lock);
        return fallback_dmg ? fallback_dmg(dpy, surf, rects, n_rects) : real_eglSwapBuffers(dpy, surf);
    }

    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_windows[i].win == s->win) {
            win_w = g_windows[i].width;
            win_h = g_windows[i].height;
            break;
        }
    }
    lookup_wl_display(dpy, &swap_interval);

    /* Detect Zink (1) or VirGL (2) once per surface while GL context is current. */
    if (s->is_zink < 0 && ensure_gl_syms()) {
        const char *renderer = (const char *)real_glGetString(GL_RENDERER);
        if (renderer) {
            if (strstr(renderer, "zink") != NULL || strstr(renderer, "Zink") != NULL) {
                s->is_zink = 1;
            } else if (strstr(renderer, "virgl") != NULL || strstr(renderer, "VirGL") != NULL) {
                s->is_zink = 2;
            } else {
                s->is_zink = 0;
            }
            wsi_log("detected renderer='%s' mode=%d surf=%p", renderer, s->is_zink, surf);
        }
    }
    if (s->is_zink == 2) {
        /* VirGL zero-copy AHB fast path: pass an 8x1 top-left damage rect (32 bytes = exact
         * LARZ/AHB1 header) so Mesa drisw copies 32 bytes instead of 10.8 MB into wl_shm. */
        EGLint cur_w = win_w, cur_h = win_h;
        if (real_eglQuerySurface) {
            real_eglQuerySurface(dpy, surf, EGL_WIDTH, &cur_w);
            real_eglQuerySurface(dpy, surf, EGL_HEIGHT, &cur_h);
        }
        pfn_eglSwapBuffersWithDamage dmg_fn =
            fallback_dmg ? fallback_dmg :
            (real_eglSwapBuffersWithDamageKHR ? real_eglSwapBuffersWithDamageKHR
                                              : real_eglSwapBuffersWithDamageEXT);
        pthread_mutex_unlock(&g_lock);
        if (dmg_fn && cur_w >= 64 && cur_h >= 64) {
            EGLint tiny_rect[4] = { 0, cur_h - 1, 8, 1 };
            return dmg_fn(dpy, surf, tiny_rect, 1);
        }
        return fallback_dmg ? fallback_dmg(dpy, surf, rects, n_rects) : real_eglSwapBuffers(dpy, surf);
    }
    if (s->is_zink != 1) {
        pthread_mutex_unlock(&g_lock);
        return fallback_dmg ? fallback_dmg(dpy, surf, rects, n_rects) : real_eglSwapBuffers(dpy, surf);
    }

    /* Ensure the caller's current draw surface is this surface. */
    if (real_eglGetCurrentSurface && real_eglGetCurrentSurface(EGL_DRAW) != surf) {
        wsi_log("skip swap: current draw surface != %p", surf);
        pthread_mutex_unlock(&g_lock);
        return fallback_dmg ? fallback_dmg(dpy, surf, rects, n_rects) : real_eglSwapBuffers(dpy, surf);
    }

    /* Check if Mesa's FBO 0 size matches the latest wl_egl_window_resize(). */
    EGLint egl_w = win_w, egl_h = win_h;
    if (real_eglQuerySurface) {
        real_eglQuerySurface(dpy, surf, EGL_WIDTH, &egl_w);
        real_eglQuerySurface(dpy, surf, EGL_HEIGHT, &egl_h);
    }
    int probe_initial_resize = 0;
    if (win_w > 2 && win_h > 2 && (egl_w != win_w || egl_h != win_h)) {
        if (egl_w <= 2 || egl_h <= 2) {
            /*
             * Firefox creates 1x1 EGL windows (especially for static xdg_popup menus),
             * resizes them via wl_egl_window_resize(win, W, H), renders Frame #1, and
             * swaps once. Mesa's eglQuerySurface may still report 1x1 even though FBO 0
             * was already rendered at (win_w, win_h). Try reading back (win_w, win_h)
             * first so Frame #1 of a static popup is never discarded.
             */
            egl_w = win_w;
            egl_h = win_h;
            probe_initial_resize = 1;
        } else if (s->resize_skips < 2) {
            /* Dynamic resize of an already-sized window: let Mesa reallocate FBO 0. */
            s->resize_skips++;
            wsi_log("resize pass-through #%d: egl=%dx%d win=%dx%d", s->resize_skips, egl_w, egl_h, win_w, win_h);
            pthread_mutex_unlock(&g_lock);
            return real_eglSwapBuffers(dpy, surf);
        }
    }
    s->resize_skips = 0;

    if (egl_w <= 0 || egl_h <= 0 || !ensure_surface_wayland(s) || !ensure_gl_syms()) {
        wsi_log("skip swap: invalid size (%dx%d) or wl/gl init failed", egl_w, egl_h);
        pthread_mutex_unlock(&g_lock);
        return fallback_dmg ? fallback_dmg(dpy, surf, rects, n_rects) : real_eglSwapBuffers(dpy, surf);
    }

    /* Drain completed release / frame events on our private queue. */
    g_wl.dispatch_pending(s->wl_dpy, s->queue);
    if (swap_interval > 0 && s->frame_pending) {
        /* Pace to compositor VSync (e.g. 120Hz Choreographer) with a safe 16ms upper bound. */
        wait_queue_bounded_ms(s->wl_dpy, s->queue, 16);
    }

    /* Pick a free double-buffered SHM slot. */
    int idx = s->next_slot & 1;
    if (s->slots[idx].busy && !s->slots[idx ^ 1].busy) {
        idx ^= 1;
    }
    s->next_slot = idx ^ 1;
    ShmSlot *slot = &s->slots[idx];
    if (!ensure_shm_slot(s, slot, egl_w, egl_h)) {
        wsi_log("ensure_shm_slot failed %dx%d", egl_w, egl_h);
        pthread_mutex_unlock(&g_lock);
        return fallback_dmg ? fallback_dmg(dpy, surf, rects, n_rects) : real_eglSwapBuffers(dpy, surf);
    }

    /* Save GL pack/read state, read FBO 0 directly into WL_SHM_FORMAT_ABGR8888/XBGR8888, restore state. */
    int prev_read_fbo = 0, prev_pack_pbo = 0;
    int prev_align = 4, prev_row_len = 0, prev_skip_px = 0, prev_skip_rows = 0;
    real_glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read_fbo);
    real_glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prev_pack_pbo);
    real_glGetIntegerv(GL_PACK_ALIGNMENT, &prev_align);
    real_glGetIntegerv(GL_PACK_ROW_LENGTH, &prev_row_len);
    real_glGetIntegerv(GL_PACK_SKIP_PIXELS, &prev_skip_px);
    real_glGetIntegerv(GL_PACK_SKIP_ROWS, &prev_skip_rows);

    if (prev_read_fbo != 0 && real_glBindFramebuffer) {
        real_glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    }
    if (prev_pack_pbo != 0 && real_glBindBuffer) {
        real_glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    if (real_glPixelStorei) {
        if (prev_align != 4) real_glPixelStorei(GL_PACK_ALIGNMENT, 4);
        if (prev_row_len != 0) real_glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        if (prev_skip_px != 0) real_glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        if (prev_skip_rows != 0) real_glPixelStorei(GL_PACK_SKIP_ROWS, 0);
    }

    real_glReadPixels(0, 0, egl_w, egl_h, GL_RGBA, GL_UNSIGNED_BYTE, slot->data);

    if (real_glPixelStorei) {
        if (prev_align != 4) real_glPixelStorei(GL_PACK_ALIGNMENT, prev_align);
        if (prev_row_len != 0) real_glPixelStorei(GL_PACK_ROW_LENGTH, prev_row_len);
        if (prev_skip_px != 0) real_glPixelStorei(GL_PACK_SKIP_PIXELS, prev_skip_px);
        if (prev_skip_rows != 0) real_glPixelStorei(GL_PACK_SKIP_ROWS, prev_skip_rows);
    }
    if (prev_pack_pbo != 0 && real_glBindBuffer) {
        real_glBindBuffer(GL_PIXEL_PACK_BUFFER, (unsigned int)prev_pack_pbo);
    }
    if (prev_read_fbo != 0 && real_glBindFramebuffer) {
        real_glBindFramebuffer(GL_READ_FRAMEBUFFER, (unsigned int)prev_read_fbo);
    }

    if (probe_initial_resize) {
        /* Verify FBO 0 actually held rendered content outside the initial 2x2 corner. */
        const uint32_t *u32 = (const uint32_t *)slot->data;
        size_t total_px = (size_t)egl_w * (size_t)egl_h;
        size_t step = total_px > 256 ? total_px / 256 : 1;
        int has_content = 0;
        for (size_t i = (size_t)egl_w * 2U; i < total_px; i += step) {
            if (u32[i] != 0) {
                has_content = 1;
                break;
            }
        }
        if (!has_content) {
            wsi_log("initial resize probe empty (%dx%d), letting Mesa reallocate FBO 0", egl_w, egl_h);
            pthread_mutex_unlock(&g_lock);
            return real_eglSwapBuffers(dpy, surf);
        }
        wsi_log("initial resize probe HIT (%dx%d) on Frame #1!", egl_w, egl_h);
    }

    /* Commit to Wayland: zero-cost GPU Y-flip on wl_surface v2+, CPU row-flip on legacy v1. */
    uint32_t sver = g_wl.get_version((struct wl_proxy *)s->surf_wrapper);
    if (sver >= 2) {
        g_wl.marshal_flags(
            (struct wl_proxy *)s->surf_wrapper,
            WL_SURFACE_SET_BUFFER_TRANSFORM,
            NULL,
            sver,
            0,
            WL_OUTPUT_TRANSFORM_FLIPPED_180
        );
    } else {
        flip_rows_inplace((uint8_t *)slot->data, egl_w, egl_h);
    }
    g_wl.marshal_flags(
        (struct wl_proxy *)s->surf_wrapper,
        WL_SURFACE_ATTACH,
        NULL,
        sver,
        0,
        slot->buffer,
        0,
        0
    );
    slot->busy = 1;

    uint32_t dmg_op = (sver >= 4) ? WL_SURFACE_DAMAGE_BUFFER : WL_SURFACE_DAMAGE;
    g_wl.marshal_flags(
        (struct wl_proxy *)s->surf_wrapper,
        dmg_op,
        NULL,
        sver,
        0,
        0,
        0,
        egl_w,
        egl_h
    );

    if (swap_interval > 0 && !s->frame_cb) {
        struct wl_callback *cb = (struct wl_callback *)g_wl.marshal_flags(
            (struct wl_proxy *)s->surf_wrapper,
            WL_SURFACE_FRAME,
            g_wl.iface_callback,
            sver,
            0,
            NULL
        );
        if (cb) {
            g_wl.set_queue((struct wl_proxy *)cb, s->queue);
            g_wl.add_listener((struct wl_proxy *)cb, (void (**)(void))g_callback_listener, s);
            s->frame_cb = cb;
            s->frame_pending = 1;
        }
    }

    g_wl.marshal_flags(
        (struct wl_proxy *)s->surf_wrapper,
        WL_SURFACE_COMMIT,
        NULL,
        sver,
        0
    );
    g_wl.flush(s->wl_dpy);

    s->frames_presented++;
    if (s->frames_presented == 1 || (s->frames_presented % 120) == 0) {
        const uint8_t *px = (const uint8_t *)slot->data;
        size_t mid = ((size_t)(egl_h / 2) * (size_t)egl_w + (size_t)(egl_w / 2)) * 4U;
        wsi_log("presented frame #%llu %dx%d sver=%u center_rgba=[%u,%u,%u,%u]",
                (unsigned long long)s->frames_presented, egl_w, egl_h, sver,
                px[mid], px[mid + 1], px[mid + 2], px[mid + 3]);
    }

    pthread_mutex_unlock(&g_lock);
    return EGL_TRUE;
}

/* ---------- Exported preload hooks ---------- */

__attribute__((visibility("default")))
struct wl_egl_window *wl_egl_window_create(struct wl_surface *surface, int width, int height) {
    ensure_wl_egl_syms();
    if (!real_wl_egl_window_create) return NULL;
    struct wl_egl_window *win = real_wl_egl_window_create(surface, width, height);
    wsi_log("wl_egl_window_create surf=%p %dx%d -> win=%p", (void *)surface, width, height, (void *)win);
    if (win) {
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_WINDOWS; i++) {
            if (!g_windows[i].win || g_windows[i].win == win) {
                g_windows[i].win = win;
                g_windows[i].wl_surf = surface;
                g_windows[i].width = width;
                g_windows[i].height = height;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
    }
    return win;
}

__attribute__((visibility("default")))
void wl_egl_window_resize(struct wl_egl_window *win, int width, int height, int dx, int dy) {
    ensure_wl_egl_syms();
    if (real_wl_egl_window_resize) {
        real_wl_egl_window_resize(win, width, height, dx, dy);
    }
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_windows[i].win == win) {
            g_windows[i].width = width;
            g_windows[i].height = height;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

__attribute__((visibility("default")))
void wl_egl_window_destroy(struct wl_egl_window *win) {
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_WINDOWS; i++) {
        if (g_windows[i].win == win) {
            memset(&g_windows[i], 0, sizeof(g_windows[i]));
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    ensure_wl_egl_syms();
    if (real_wl_egl_window_destroy) {
        real_wl_egl_window_destroy(win);
    }
}

__attribute__((visibility("default")))
EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id) {
    ensure_egl_syms();
    if (!real_eglGetDisplay) return EGL_NO_DISPLAY;
    EGLDisplay dpy = real_eglGetDisplay(display_id);
    if (dpy != EGL_NO_DISPLAY && display_id != NULL) {
        register_display(dpy, (struct wl_display *)display_id);
    }
    return dpy;
}

__attribute__((visibility("default")))
EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const EGLAttrib *attrib_list) {
    ensure_egl_syms();
    if (!real_eglGetPlatformDisplay) return EGL_NO_DISPLAY;
    EGLDisplay dpy = real_eglGetPlatformDisplay(platform, native_display, attrib_list);
    if (dpy != EGL_NO_DISPLAY && platform == EGL_PLATFORM_WAYLAND_KHR && native_display) {
        register_display(dpy, (struct wl_display *)native_display);
    }
    return dpy;
}

__attribute__((visibility("default")))
EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attrib_list) {
    ensure_egl_syms();
    if (!real_eglGetPlatformDisplayEXT) return EGL_NO_DISPLAY;
    EGLDisplay dpy = real_eglGetPlatformDisplayEXT(platform, native_display, attrib_list);
    if (dpy != EGL_NO_DISPLAY && platform == EGL_PLATFORM_WAYLAND_KHR && native_display) {
        register_display(dpy, (struct wl_display *)native_display);
    }
    return dpy;
}

__attribute__((visibility("default")))
EGLSurface eglCreateWindowSurface(
    EGLDisplay dpy,
    EGLConfig config,
    EGLNativeWindowType win,
    const EGLint *attrib_list
) {
    ensure_egl_syms();
    if (!real_eglCreateWindowSurface) return EGL_NO_SURFACE;
    EGLSurface surf = real_eglCreateWindowSurface(dpy, config, win, attrib_list);
    if (surf != EGL_NO_SURFACE) {
        register_window_surface(dpy, config, (struct wl_egl_window *)win, surf);
    }
    return surf;
}

__attribute__((visibility("default")))
EGLSurface eglCreatePlatformWindowSurface(
    EGLDisplay dpy,
    EGLConfig config,
    void *native_window,
    const EGLAttrib *attrib_list
) {
    ensure_egl_syms();
    if (!real_eglCreatePlatformWindowSurface) return EGL_NO_SURFACE;
    EGLSurface surf = real_eglCreatePlatformWindowSurface(dpy, config, native_window, attrib_list);
    if (surf != EGL_NO_SURFACE) {
        register_window_surface(dpy, config, (struct wl_egl_window *)native_window, surf);
    }
    return surf;
}

__attribute__((visibility("default")))
EGLSurface eglCreatePlatformWindowSurfaceEXT(
    EGLDisplay dpy,
    EGLConfig config,
    void *native_window,
    const EGLint *attrib_list
) {
    ensure_egl_syms();
    if (!real_eglCreatePlatformWindowSurfaceEXT) return EGL_NO_SURFACE;
    EGLSurface surf = real_eglCreatePlatformWindowSurfaceEXT(dpy, config, native_window, attrib_list);
    if (surf != EGL_NO_SURFACE) {
        register_window_surface(dpy, config, (struct wl_egl_window *)native_window, surf);
    }
    return surf;
}

__attribute__((visibility("default")))
EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    ensure_egl_syms();
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_SURFACES; i++) {
        if (g_surfaces[i].egl_surf == surface) {
            cleanup_surface_entry(&g_surfaces[i]);
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return real_eglDestroySurface ? real_eglDestroySurface(dpy, surface) : EGL_FALSE;
}

__attribute__((visibility("default")))
EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    ensure_egl_syms();
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DISPLAYS; i++) {
        if (g_displays[i].egl_dpy == dpy) {
            g_displays[i].swap_interval = interval;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return real_eglSwapInterval ? real_eglSwapInterval(dpy, interval) : EGL_FALSE;
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    return swap_impl(dpy, surface, NULL, 0, NULL);
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffersWithDamageKHR(
    EGLDisplay dpy,
    EGLSurface surface,
    const EGLint *rects,
    EGLint n_rects
) {
    ensure_egl_syms();
    return swap_impl(dpy, surface, rects, n_rects, real_eglSwapBuffersWithDamageKHR);
}

__attribute__((visibility("default")))
EGLBoolean eglSwapBuffersWithDamageEXT(
    EGLDisplay dpy,
    EGLSurface surface,
    const EGLint *rects,
    EGLint n_rects
) {
    ensure_egl_syms();
    return swap_impl(dpy, surface, rects, n_rects, real_eglSwapBuffersWithDamageEXT);
}

__attribute__((visibility("default")))
EGLBoolean eglSetDamageRegionKHR(
    EGLDisplay dpy,
    EGLSurface surface,
    EGLint *rects,
    EGLint n_rects
) {
    ensure_egl_syms();
    pthread_mutex_lock(&g_lock);
    int is_tracked_zink = 0;
    for (int i = 0; i < MAX_SURFACES; i++) {
        if (g_surfaces[i].egl_surf == surface && g_surfaces[i].is_zink == 1) {
            is_tracked_zink = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (is_tracked_zink) {
        return EGL_TRUE;
    }
    return real_eglSetDamageRegionKHR ? real_eglSetDamageRegionKHR(dpy, surface, rects, n_rects) : EGL_TRUE;
}

static void *lookup_hooked_egl_proc(const char *procname) {
    if (!procname || procname[0] != 'e') return NULL;
    if (strcmp(procname, "eglGetDisplay") == 0) return (void *)eglGetDisplay;
    if (strcmp(procname, "eglGetPlatformDisplay") == 0) return (void *)eglGetPlatformDisplay;
    if (strcmp(procname, "eglGetPlatformDisplayEXT") == 0) return (void *)eglGetPlatformDisplayEXT;
    if (strcmp(procname, "eglCreateWindowSurface") == 0) return (void *)eglCreateWindowSurface;
    if (strcmp(procname, "eglCreatePlatformWindowSurface") == 0) return (void *)eglCreatePlatformWindowSurface;
    if (strcmp(procname, "eglCreatePlatformWindowSurfaceEXT") == 0) return (void *)eglCreatePlatformWindowSurfaceEXT;
    if (strcmp(procname, "eglDestroySurface") == 0) return (void *)eglDestroySurface;
    if (strcmp(procname, "eglSwapInterval") == 0) return (void *)eglSwapInterval;
    if (strcmp(procname, "eglSwapBuffers") == 0) return (void *)eglSwapBuffers;
    if (strcmp(procname, "eglSwapBuffersWithDamageKHR") == 0) return (void *)eglSwapBuffersWithDamageKHR;
    if (strcmp(procname, "eglSwapBuffersWithDamageEXT") == 0) return (void *)eglSwapBuffersWithDamageEXT;
    if (strcmp(procname, "eglSetDamageRegionKHR") == 0) return (void *)eglSetDamageRegionKHR;
    return NULL;
}

__attribute__((visibility("default")))
void *eglGetProcAddress(const char *procname) {
    ensure_egl_syms();
    void *orig = real_eglGetProcAddress ? real_eglGetProcAddress(procname) : NULL;
    if (!orig) return NULL;
    void *hook = lookup_hooked_egl_proc(procname);
    if (hook) {
        if (strcmp(procname, "eglGetPlatformDisplayEXT") == 0 && !real_eglGetPlatformDisplayEXT) {
            real_eglGetPlatformDisplayEXT = (pfn_eglGetPlatformDisplayEXT)orig;
        } else if (strcmp(procname, "eglCreatePlatformWindowSurfaceEXT") == 0 && !real_eglCreatePlatformWindowSurfaceEXT) {
            real_eglCreatePlatformWindowSurfaceEXT = (pfn_eglCreatePlatformWindowSurfaceEXT)orig;
        } else if (strcmp(procname, "eglSwapBuffersWithDamageKHR") == 0 && !real_eglSwapBuffersWithDamageKHR) {
            real_eglSwapBuffersWithDamageKHR = (pfn_eglSwapBuffersWithDamage)orig;
        } else if (strcmp(procname, "eglSwapBuffersWithDamageEXT") == 0 && !real_eglSwapBuffersWithDamageEXT) {
            real_eglSwapBuffersWithDamageEXT = (pfn_eglSwapBuffersWithDamage)orig;
        } else if (strcmp(procname, "eglSetDamageRegionKHR") == 0 && !real_eglSetDamageRegionKHR) {
            real_eglSetDamageRegionKHR = (pfn_eglSetDamageRegionKHR)orig;
        }
        return hook;
    }
    return orig;
}

/*
 * Intercept `dlsym` for apps that load `libEGL.so.1` / `libwayland-egl.so.1` dynamically via
 * `dlopen()` + `dlsym(handle, ...)` (e.g. Firefox/Gecko `GLLibraryEGL`).
 *
 * The fast path for `handle == RTLD_NEXT` or non-EGL/wl_egl symbol names compiles to a direct
 * tail-call (`br`) into glibc's real `dlsym`, preserving the caller's exact return address so
 * `RTLD_NEXT` resolution in other preloaded libraries is never disturbed.
 */
static void *dlsym_intercept_slow(void *handle, const char *symbol) {
    if (!g_real_dlsym) init_real_dlsym();
    if (!g_real_dlsym) return NULL;

    void *orig = g_real_dlsym(handle, symbol);
    if (!orig) return NULL;

    if (symbol[0] == 'w') {
        if (strcmp(symbol, "wl_egl_window_create") == 0) {
            if (!real_wl_egl_window_create) real_wl_egl_window_create = (pfn_wl_egl_window_create)orig;
            return (void *)wl_egl_window_create;
        }
        if (strcmp(symbol, "wl_egl_window_resize") == 0) {
            if (!real_wl_egl_window_resize) real_wl_egl_window_resize = (pfn_wl_egl_window_resize)orig;
            return (void *)wl_egl_window_resize;
        }
        if (strcmp(symbol, "wl_egl_window_destroy") == 0) {
            if (!real_wl_egl_window_destroy) real_wl_egl_window_destroy = (pfn_wl_egl_window_destroy)orig;
            return (void *)wl_egl_window_destroy;
        }
        return orig;
    }

    if (strcmp(symbol, "eglGetProcAddress") == 0) {
        if (!real_eglGetProcAddress) real_eglGetProcAddress = (pfn_eglGetProcAddress)orig;
        capture_egl_helpers_from_handle(handle);
        return (void *)eglGetProcAddress;
    }

    void *hook = lookup_hooked_egl_proc(symbol);
    if (hook) {
        capture_egl_helpers_from_handle(handle);
        if (strcmp(symbol, "eglGetDisplay") == 0 && !real_eglGetDisplay) {
            real_eglGetDisplay = (pfn_eglGetDisplay)orig;
        } else if (strcmp(symbol, "eglGetPlatformDisplay") == 0 && !real_eglGetPlatformDisplay) {
            real_eglGetPlatformDisplay = (pfn_eglGetPlatformDisplay)orig;
        } else if (strcmp(symbol, "eglGetPlatformDisplayEXT") == 0 && !real_eglGetPlatformDisplayEXT) {
            real_eglGetPlatformDisplayEXT = (pfn_eglGetPlatformDisplayEXT)orig;
        } else if (strcmp(symbol, "eglCreateWindowSurface") == 0 && !real_eglCreateWindowSurface) {
            real_eglCreateWindowSurface = (pfn_eglCreateWindowSurface)orig;
        } else if (strcmp(symbol, "eglCreatePlatformWindowSurface") == 0 && !real_eglCreatePlatformWindowSurface) {
            real_eglCreatePlatformWindowSurface = (pfn_eglCreatePlatformWindowSurface)orig;
        } else if (strcmp(symbol, "eglCreatePlatformWindowSurfaceEXT") == 0 && !real_eglCreatePlatformWindowSurfaceEXT) {
            real_eglCreatePlatformWindowSurfaceEXT = (pfn_eglCreatePlatformWindowSurfaceEXT)orig;
        } else if (strcmp(symbol, "eglDestroySurface") == 0 && !real_eglDestroySurface) {
            real_eglDestroySurface = (pfn_eglDestroySurface)orig;
        } else if (strcmp(symbol, "eglSwapInterval") == 0 && !real_eglSwapInterval) {
            real_eglSwapInterval = (pfn_eglSwapInterval)orig;
        } else if (strcmp(symbol, "eglSwapBuffers") == 0 && !real_eglSwapBuffers) {
            real_eglSwapBuffers = (pfn_eglSwapBuffers)orig;
        } else if (strcmp(symbol, "eglSwapBuffersWithDamageKHR") == 0 && !real_eglSwapBuffersWithDamageKHR) {
            real_eglSwapBuffersWithDamageKHR = (pfn_eglSwapBuffersWithDamage)orig;
        } else if (strcmp(symbol, "eglSwapBuffersWithDamageEXT") == 0 && !real_eglSwapBuffersWithDamageEXT) {
            real_eglSwapBuffersWithDamageEXT = (pfn_eglSwapBuffersWithDamage)orig;
        } else if (strcmp(symbol, "eglSetDamageRegionKHR") == 0 && !real_eglSetDamageRegionKHR) {
            real_eglSetDamageRegionKHR = (pfn_eglSetDamageRegionKHR)orig;
        }
        return hook;
    }

    return orig;
}

__attribute__((visibility("default")))
void *dlsym(void *handle, const char *symbol) {
    if (__builtin_expect(
            g_real_dlsym != NULL &&
            (handle == RTLD_NEXT || (symbol[0] != 'e' && symbol[0] != 'w')),
            1)) {
        return g_real_dlsym(handle, symbol);
    }
    if (handle == RTLD_NEXT || (symbol[0] != 'e' && symbol[0] != 'w')) {
        init_real_dlsym();
        return g_real_dlsym ? g_real_dlsym(handle, symbol) : NULL;
    }
    return dlsym_intercept_slow(handle, symbol);
}
