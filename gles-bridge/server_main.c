#define _GNU_SOURCE
#include "protocol.h"
#include "gen/gles_ops_gen.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <android/log.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define LOG_TAG "LarGlesServer"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#ifndef EGL_ANDROID_get_native_client_buffer
typedef EGLClientBuffer (EGLAPIENTRYP PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)(const struct AHardwareBuffer *buffer);
#endif
#ifndef EGL_ANDROID_native_fence_sync
#define EGL_SYNC_NATIVE_FENCE_ANDROID          0x3144
#define EGL_NO_NATIVE_FENCE_FD_ANDROID         -1
typedef EGLint (EGLAPIENTRYP PFNEGLDUPNATIVEFENCEFDANDROIDPROC)(EGLDisplay dpy, EGLSyncKHR sync);
#endif
#ifndef EGL_NATIVE_BUFFER_ANDROID
#define EGL_NATIVE_BUFFER_ANDROID              0x3140
#endif
#ifndef EGL_KHR_gl_texture_2D_image
#define EGL_GL_TEXTURE_2D_KHR                  0x30B1
#define EGL_GL_TEXTURE_LEVEL_KHR               0x30BC
#endif
#ifndef GL_EXT_disjoint_timer_query
typedef void (GL_APIENTRYP PFNGLGETQUERYOBJECTUI64VEXTPROC)(GLuint id, GLenum pname, GLuint64 *params);
typedef void (GL_APIENTRYP PFNGLQUERYCOUNTEREXTPROC)(GLuint id, GLenum target);
#endif

/* ---------- AHB Sideband Client (lar-ahb.sock -> wayland-bridge) ---------- */

#define LAR_AHB_OP_REGISTER   1u
#define LAR_AHB_OP_UNREGISTER 2u
#define LAR_AHB_OP_SET_FENCE  3u

typedef struct __attribute__((packed)) {
    uint32_t op;
    uint32_t flags;
    uint64_t token_id;
    uint32_t width;
    uint32_t height;
    uint64_t gen;
} lar_ahb_msg_t;

static struct {
    pthread_mutex_t lock;
    int fd;
    uint64_t next_token;
} g_ahb = { PTHREAD_MUTEX_INITIALIZER, -1, (3ULL << 40) };

static bool send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool recv_all(int fd, void *buf, size_t len) {
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

static int ahb_connect_locked(void) {
    if (g_ahb.fd >= 0) return g_ahb.fd;
    const char *path = getenv("LAR_AHB_SOCK");
    if (!path || !path[0]) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    strcpy(addr.sun_path, path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    g_ahb.fd = fd;
    return fd;
}

static void ahb_disconnect_locked(void) {
    if (g_ahb.fd >= 0) {
        close(g_ahb.fd);
        g_ahb.fd = -1;
    }
}

static uint64_t ahb_register(AHardwareBuffer *ahb, uint32_t w, uint32_t h) {
    if (!ahb) return 0;
    pthread_mutex_lock(&g_ahb.lock);
    int fd = ahb_connect_locked();
    if (fd < 0) {
        pthread_mutex_unlock(&g_ahb.lock);
        return 0;
    }
    uint64_t tok = ++g_ahb.next_token;
    lar_ahb_msg_t msg = {
        .op = LAR_AHB_OP_REGISTER, .flags = 0, .token_id = tok, .width = w, .height = h, .gen = 0
    };
    uint8_t ack = 0;
    if (!send_all(fd, &msg, sizeof(msg)) ||
        AHardwareBuffer_sendHandleToUnixSocket(ahb, fd) != 0 ||
        !recv_all(fd, &ack, 1) || ack != 1) {
        ahb_disconnect_locked();
        pthread_mutex_unlock(&g_ahb.lock);
        return 0;
    }
    pthread_mutex_unlock(&g_ahb.lock);
    return tok;
}

static void ahb_unregister(uint64_t tok) {
    if (!tok) return;
    pthread_mutex_lock(&g_ahb.lock);
    if (g_ahb.fd >= 0) {
        lar_ahb_msg_t msg = {
            .op = LAR_AHB_OP_UNREGISTER, .flags = 0, .token_id = tok, .width = 0, .height = 0, .gen = 0
        };
        uint8_t ack = 0;
        if (!send_all(g_ahb.fd, &msg, sizeof(msg)) || !recv_all(g_ahb.fd, &ack, 1)) {
            ahb_disconnect_locked();
        }
    }
    pthread_mutex_unlock(&g_ahb.lock);
}

static void ahb_set_fence(uint64_t tok, uint64_t gen, int fence_fd) {
    if (!tok) {
        if (fence_fd >= 0) close(fence_fd);
        return;
    }
    pthread_mutex_lock(&g_ahb.lock);
    int fd = g_ahb.fd;
    if (fd < 0) {
        pthread_mutex_unlock(&g_ahb.lock);
        if (fence_fd >= 0) close(fence_fd);
        return;
    }
    lar_ahb_msg_t msg = {
        .op = LAR_AHB_OP_SET_FENCE,
        .flags = (fence_fd >= 0) ? 1u : 0u,
        .token_id = tok,
        .width = 0,
        .height = 0,
        .gen = gen,
    };
    struct iovec iov = { .iov_base = &msg, .iov_len = sizeof(msg) };
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    union {
        char buf[CMSG_SPACE(sizeof(int))];
        struct cmsghdr align;
    } cmsg_u;
    if (fence_fd >= 0) {
        memset(&cmsg_u, 0, sizeof(cmsg_u));
        mh.msg_control = cmsg_u.buf;
        mh.msg_controllen = sizeof(cmsg_u.buf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fence_fd, sizeof(int));
    }
    ssize_t n;
    do {
        n = sendmsg(fd, &mh, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof(msg)) {
        ahb_disconnect_locked();
    }
    pthread_mutex_unlock(&g_ahb.lock);
    if (fence_fd >= 0) close(fence_fd);
}

/* ---------- Global Android EGL Display & Extensions ---------- */

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static pthread_mutex_t g_obj_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_next_id = 1;

static PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC g_eglGetNativeClientBufferANDROID = NULL;
static PFNEGLCREATEIMAGEKHRPROC               g_eglCreateImageKHR = NULL;
static PFNEGLDESTROYIMAGEKHRPROC              g_eglDestroyImageKHR = NULL;
static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC    g_glEGLImageTargetTexture2DOES = NULL;
static PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC g_glEGLImageTargetRBO = NULL;
static PFNEGLCREATESYNCKHRPROC                g_eglCreateSyncKHR = NULL;
static PFNEGLDESTROYSYNCKHRPROC               g_eglDestroySyncKHR = NULL;
static PFNEGLCLIENTWAITSYNCKHRPROC            g_eglClientWaitSyncKHR = NULL;
static PFNEGLWAITSYNCKHRPROC                  g_eglWaitSyncKHR = NULL;
static PFNEGLGETSYNCATTRIBKHRPROC             g_eglGetSyncAttribKHR = NULL;
static PFNEGLDUPNATIVEFENCEFDANDROIDPROC      g_eglDupNativeFenceFDANDROID = NULL;
static PFNGLGETQUERYOBJECTUI64VEXTPROC        g_glGetQueryObjectui64vEXT = NULL;
static PFNGLQUERYCOUNTEREXTPROC               g_glQueryCounterEXT = NULL;

static bool g_has_surfaceless = false;
static bool g_has_native_fence = false;

typedef struct {
    lar_egl_config_info_t info;
    EGLConfig egl_cfg;
} host_config_t;

static host_config_t g_configs[32];
static int g_config_count = 0;

static bool init_android_egl(void) {
    pthread_mutex_lock(&g_obj_lock);
    if (g_dpy != EGL_NO_DISPLAY) {
        pthread_mutex_unlock(&g_obj_lock);
        return true;
    }
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (g_dpy == EGL_NO_DISPLAY) {
        LOGE("eglGetDisplay(EGL_DEFAULT_DISPLAY) failed");
        pthread_mutex_unlock(&g_obj_lock);
        return false;
    }
    EGLint maj = 0, min = 0;
    if (!eglInitialize(g_dpy, &maj, &min)) {
        LOGE("eglInitialize failed: 0x%x", eglGetError());
        g_dpy = EGL_NO_DISPLAY;
        pthread_mutex_unlock(&g_obj_lock);
        return false;
    }
    const char *exts = eglQueryString(g_dpy, EGL_EXTENSIONS);
    g_has_surfaceless = exts && strstr(exts, "EGL_KHR_surfaceless_context") != NULL;
    g_has_native_fence = exts && strstr(exts, "EGL_ANDROID_native_fence_sync") != NULL;

    g_eglGetNativeClientBufferANDROID = (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    g_eglCreateImageKHR = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    g_eglDestroyImageKHR = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    g_glEGLImageTargetTexture2DOES = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    g_glEGLImageTargetRBO = (PFNGLEGLIMAGETARGETRENDERBUFFERSTORAGEOESPROC)eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES");
    g_eglCreateSyncKHR = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
    g_eglDestroySyncKHR = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
    g_eglClientWaitSyncKHR = (PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR");
    g_eglWaitSyncKHR = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
    g_eglGetSyncAttribKHR = (PFNEGLGETSYNCATTRIBKHRPROC)eglGetProcAddress("eglGetSyncAttribKHR");
    g_eglDupNativeFenceFDANDROID = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
    g_glGetQueryObjectui64vEXT = (PFNGLGETQUERYOBJECTUI64VEXTPROC)eglGetProcAddress("glGetQueryObjectui64vEXT");
    g_glQueryCounterEXT = (PFNGLQUERYCOUNTEREXTPROC)eglGetProcAddress("glQueryCounterEXT");

    /* Collect clean RGBA8888 ES2/ES3 configs (both with and without depth/stencil) */
    static const EGLint queries[][17] = {
        { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
          EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE },
        { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
          EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_NONE },
        { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
          EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE },
        { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
          EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 0,
          EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE },
    };
    g_config_count = 0;
    for (int q = 0; q < 4 && g_config_count < 32; q++) {
        EGLConfig cfgs[8];
        EGLint n = 0;
        if (!eglChooseConfig(g_dpy, queries[q], cfgs, 8, &n)) continue;
        for (EGLint i = 0; i < n && g_config_count < 32; i++) {
            bool dup = false;
            for (int j = 0; j < g_config_count; j++) {
                if (g_configs[j].egl_cfg == cfgs[i]) { dup = true; break; }
            }
            if (dup) continue;
            EGLint r=0, g=0, b=0, a=0, d=0, s=0, sb=0, smp=0, rt=0, bs=0, vid=0;
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_RED_SIZE, &r);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_GREEN_SIZE, &g);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_BLUE_SIZE, &b);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_ALPHA_SIZE, &a);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_DEPTH_SIZE, &d);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_STENCIL_SIZE, &s);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_SAMPLE_BUFFERS, &sb);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_SAMPLES, &smp);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_RENDERABLE_TYPE, &rt);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_BUFFER_SIZE, &bs);
            eglGetConfigAttrib(g_dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &vid);
            if (smp > 0) continue; /* keep non-MSAA window configs clean */
            host_config_t *hc = &g_configs[g_config_count++];
            hc->egl_cfg = cfgs[i];
            hc->info = (lar_egl_config_info_t){
                .config_id = (uint32_t)g_config_count,
                .red_size = r, .green_size = g, .blue_size = b, .alpha_size = a,
                .depth_size = d, .stencil_size = s,
                .sample_buffers = sb, .samples = smp,
                .surface_type = EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
                .renderable_type = rt | EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT,
                .buffer_size = bs,
                .native_visual_id = vid ? vid : 1,
            };
        }
    }
    LOGI("Android EGL %d.%d initialized (%d configs, surfaceless=%d, native_fence=%d, eglImage=%d)",
         maj, min, g_config_count, g_has_surfaceless, g_has_native_fence,
         (g_eglCreateImageKHR && g_glEGLImageTargetTexture2DOES) ? 1 : 0);
    pthread_mutex_unlock(&g_obj_lock);
    return g_config_count > 0;
}

static EGLConfig lookup_egl_config(uint32_t config_id) {
    if (config_id >= 1 && (int)config_id <= g_config_count) {
        return g_configs[config_id - 1].egl_cfg;
    }
    return g_config_count > 0 ? g_configs[0].egl_cfg : NULL;
}

/* ---------- Shared Object Tables (Contexts, Surfaces, EGLImages, Syncs) ---------- */

#define LAR_SURF_SLOTS 3

typedef struct {
    uint64_t id;
    bool is_pbuffer;
    int width;
    int height;
    int depth_size;
    int stencil_size;
    int alpha_size;
    EGLSurface pbuf;

    /* Triple-buffered AFBC Zero-Copy AHardwareBuffer swapchain (window surfaces) */
    AHardwareBuffer *ahb[LAR_SURF_SLOTS];
    uint64_t ahb_token[LAR_SURF_SLOTS];
    EGLImageKHR egl_img[LAR_SURF_SLOTS];
    int slot;
    uint32_t alloc_gen;
    uint32_t swap_gen;
} host_surface_t;

typedef struct {
    uint64_t id;
    EGLContext egl_ctx;
    EGLSurface dummy_pbuf;

    /* Virtual FBO 0 for window surfaces (bound per-context since FBOs are not shared) */
    GLuint default_fbo;
    GLuint color_tex[LAR_SURF_SLOTS];
    GLuint ds_rbo;
    uint64_t bound_surf_id;
    uint32_t bound_alloc_gen;
    int bound_ds_w;
    int bound_ds_h;
    bool bound_has_ds;
    bool viewport_initialized;

    GLuint guest_draw_fbo;
    GLuint guest_read_fbo;
    GLuint client_vbo[16];
    GLuint client_ibo;
} host_context_t;

typedef struct { uint64_t id; EGLImageKHR img; } host_image_t;
typedef struct { uint64_t id; EGLSyncKHR sync; } host_esync_t;
typedef struct { uint64_t id; GLsync sync; } host_gsync_t;

#define MAX_CTX_OBJ   256
#define MAX_SURF_OBJ  256
#define MAX_IMG_OBJ   2048
#define MAX_SYNC_OBJ  2048

static host_context_t *g_ctxs[MAX_CTX_OBJ];
static host_surface_t *g_surfs[MAX_SURF_OBJ];
static host_image_t    g_imgs[MAX_IMG_OBJ];
static host_esync_t    g_esyncs[MAX_SYNC_OBJ];
static host_gsync_t    g_gsyncs[MAX_SYNC_OBJ];

static host_context_t *find_ctx_locked(uint64_t id) {
    if (!id) return NULL;
    for (int i = 0; i < MAX_CTX_OBJ; i++) {
        if (g_ctxs[i] && g_ctxs[i]->id == id) return g_ctxs[i];
    }
    return NULL;
}

static host_surface_t *find_surf_locked(uint64_t id) {
    if (!id) return NULL;
    for (int i = 0; i < MAX_SURF_OBJ; i++) {
        if (g_surfs[i] && g_surfs[i]->id == id) return g_surfs[i];
    }
    return NULL;
}

static uint64_t store_egl_image(EGLImageKHR img) {
    pthread_mutex_lock(&g_obj_lock);
    uint64_t id = ++g_next_id;
    for (int i = 0; i < MAX_IMG_OBJ; i++) {
        if (g_imgs[i].id == 0) {
            g_imgs[i].id = id;
            g_imgs[i].img = img;
            pthread_mutex_unlock(&g_obj_lock);
            return id;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return 0;
}

static EGLImageKHR lookup_egl_image(uint64_t id) {
    if (!id) return EGL_NO_IMAGE_KHR;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_IMG_OBJ; i++) {
        if (g_imgs[i].id == id) {
            EGLImageKHR img = g_imgs[i].img;
            pthread_mutex_unlock(&g_obj_lock);
            return img;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return EGL_NO_IMAGE_KHR;
}

static EGLImageKHR remove_egl_image(uint64_t id) {
    if (!id) return EGL_NO_IMAGE_KHR;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_IMG_OBJ; i++) {
        if (g_imgs[i].id == id) {
            EGLImageKHR img = g_imgs[i].img;
            g_imgs[i].id = 0;
            g_imgs[i].img = EGL_NO_IMAGE_KHR;
            pthread_mutex_unlock(&g_obj_lock);
            return img;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return EGL_NO_IMAGE_KHR;
}

static uint64_t store_esync(EGLSyncKHR s) {
    pthread_mutex_lock(&g_obj_lock);
    uint64_t id = ++g_next_id;
    for (int i = 0; i < MAX_SYNC_OBJ; i++) {
        if (g_esyncs[i].id == 0) {
            g_esyncs[i].id = id;
            g_esyncs[i].sync = s;
            pthread_mutex_unlock(&g_obj_lock);
            return id;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return 0;
}

static EGLSyncKHR lookup_esync(uint64_t id) {
    if (!id) return EGL_NO_SYNC_KHR;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_SYNC_OBJ; i++) {
        if (g_esyncs[i].id == id) {
            EGLSyncKHR s = g_esyncs[i].sync;
            pthread_mutex_unlock(&g_obj_lock);
            return s;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return EGL_NO_SYNC_KHR;
}

static EGLSyncKHR remove_esync(uint64_t id) {
    if (!id) return EGL_NO_SYNC_KHR;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_SYNC_OBJ; i++) {
        if (g_esyncs[i].id == id) {
            EGLSyncKHR s = g_esyncs[i].sync;
            g_esyncs[i].id = 0;
            g_esyncs[i].sync = EGL_NO_SYNC_KHR;
            pthread_mutex_unlock(&g_obj_lock);
            return s;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return EGL_NO_SYNC_KHR;
}

static uint64_t store_gsync(GLsync s) {
    pthread_mutex_lock(&g_obj_lock);
    uint64_t id = ++g_next_id;
    for (int i = 0; i < MAX_SYNC_OBJ; i++) {
        if (g_gsyncs[i].id == 0) {
            g_gsyncs[i].id = id;
            g_gsyncs[i].sync = s;
            pthread_mutex_unlock(&g_obj_lock);
            return id;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return 0;
}

static GLsync lookup_gsync(uint64_t id) {
    if (!id) return NULL;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_SYNC_OBJ; i++) {
        if (g_gsyncs[i].id == id) {
            GLsync s = g_gsyncs[i].sync;
            pthread_mutex_unlock(&g_obj_lock);
            return s;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return NULL;
}

static GLsync remove_gsync(uint64_t id) {
    if (!id) return NULL;
    pthread_mutex_lock(&g_obj_lock);
    for (int i = 0; i < MAX_SYNC_OBJ; i++) {
        if (g_gsyncs[i].id == id) {
            GLsync s = g_gsyncs[i].sync;
            g_gsyncs[i].id = 0;
            g_gsyncs[i].sync = NULL;
            pthread_mutex_unlock(&g_obj_lock);
            return s;
        }
    }
    pthread_mutex_unlock(&g_obj_lock);
    return NULL;
}

/* ---------- Triple-Buffered AFBC AHardwareBuffer Swapchain ---------- */

static void free_surface_ahbs(host_surface_t *s) {
    for (int i = 0; i < LAR_SURF_SLOTS; i++) {
        if (s->egl_img[i] != EGL_NO_IMAGE_KHR && g_eglDestroyImageKHR) {
            g_eglDestroyImageKHR(g_dpy, s->egl_img[i]);
            s->egl_img[i] = EGL_NO_IMAGE_KHR;
        }
        if (s->ahb_token[i]) {
            ahb_unregister(s->ahb_token[i]);
            s->ahb_token[i] = 0;
        }
        if (s->ahb[i]) {
            AHardwareBuffer_release(s->ahb[i]);
            s->ahb[i] = NULL;
        }
    }
}

static bool alloc_surface_ahbs(host_surface_t *s, int width, int height) {
    if (width <= 0) width = 1;
    if (height <= 0) height = 1;
    if (s->ahb[0] && s->width == width && s->height == height) return true;
    free_surface_ahbs(s);

    /* Try GPU-only AFBC/UBWC compressed framebuffer first (fastest on Mali/Adreno/Xclipse),
     * then fall back to linear CPU-mappable AHB for strict/older Gralloc drivers (e.g. PowerVR). */
    const uint64_t usage_modes[2] = {
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER,
        AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
            AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
    };
    const EGLint img_attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };

    for (int mode = 0; mode < 2; mode++) {
        AHardwareBuffer_Desc desc;
        memset(&desc, 0, sizeof(desc));
        desc.width = (uint32_t)width;
        desc.height = (uint32_t)height;
        desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        desc.usage = usage_modes[mode];

        bool ok = true;
        for (int i = 0; i < LAR_SURF_SLOTS; i++) {
            AHardwareBuffer *buf = NULL;
            if (AHardwareBuffer_allocate(&desc, &buf) != 0 || !buf) {
                LOGW("AHardwareBuffer_allocate(%dx%d, mode=%d) failed", width, height, mode);
                ok = false;
                break;
            }
            EGLClientBuffer cb = g_eglGetNativeClientBufferANDROID ? g_eglGetNativeClientBufferANDROID(buf) : NULL;
            EGLImageKHR img = (cb && g_eglCreateImageKHR)
                ? g_eglCreateImageKHR(g_dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, img_attrs)
                : EGL_NO_IMAGE_KHR;
            if (img == EGL_NO_IMAGE_KHR) {
                LOGW("eglCreateImageKHR(EGL_NATIVE_BUFFER_ANDROID %dx%d, mode=%d) failed: 0x%x",
                     width, height, mode, eglGetError());
                AHardwareBuffer_release(buf);
                ok = false;
                break;
            }
            uint64_t tok = ahb_register(buf, (uint32_t)width, (uint32_t)height);
            if (!tok) {
                LOGW("ahb_register(%dx%d) failed (lar-ahb.sock unreachable?)", width, height);
            }
            s->ahb[i] = buf;
            s->egl_img[i] = img;
            s->ahb_token[i] = tok;
        }
        if (ok) {
            s->width = width;
            s->height = height;
            s->slot = 0;
            s->alloc_gen++;
            LOGI("Allocated 3x %s AHB swapchain surf=%llu %dx%d tok0=%llu",
                 mode == 0 ? "AFBC" : "linear",
                 (unsigned long long)s->id, width, height, (unsigned long long)s->ahb_token[0]);
            return true;
        }
        free_surface_ahbs(s);
    }
    LOGE("All AHardwareBuffer allocation modes failed for %dx%d", width, height);
    return false;
}

static void bind_window_surface_to_ctx(host_context_t *ctx, host_surface_t *surf) {
    if (!ctx || !surf || surf->is_pbuffer) return;
    if (!surf->ahb[0]) {
        if (!alloc_surface_ahbs(surf, surf->width, surf->height)) return;
    }

    GLint prev_tex = 0, prev_rbo = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &prev_rbo);

    if (!ctx->default_fbo) {
        glGenFramebuffers(1, &ctx->default_fbo);
        glGenTextures(LAR_SURF_SLOTS, ctx->color_tex);
        for (int i = 0; i < LAR_SURF_SLOTS; i++) {
            glBindTexture(GL_TEXTURE_2D, ctx->color_tex[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
    }

    bool need_rebind_imgs = (ctx->bound_surf_id != surf->id || ctx->bound_alloc_gen != surf->alloc_gen);
    if (need_rebind_imgs && g_glEGLImageTargetTexture2DOES) {
        for (int i = 0; i < LAR_SURF_SLOTS; i++) {
            glBindTexture(GL_TEXTURE_2D, ctx->color_tex[i]);
            g_glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, (GLeglImageOES)surf->egl_img[i]);
        }
        ctx->bound_surf_id = surf->id;
        ctx->bound_alloc_gen = surf->alloc_gen;
    }

    bool want_ds = (surf->depth_size > 0 || surf->stencil_size > 0);
    if (want_ds && (!ctx->ds_rbo || ctx->bound_ds_w != surf->width || ctx->bound_ds_h != surf->height)) {
        if (!ctx->ds_rbo) glGenRenderbuffers(1, &ctx->ds_rbo);
        glBindRenderbuffer(GL_RENDERBUFFER, ctx->ds_rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, surf->width, surf->height);
        ctx->bound_ds_w = surf->width;
        ctx->bound_ds_h = surf->height;
        ctx->bound_has_ds = true;
    }

    glBindFramebuffer(GL_FRAMEBUFFER, ctx->default_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctx->color_tex[surf->slot], 0);
    if (want_ds && ctx->ds_rbo) {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, ctx->ds_rbo);
    } else {
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
    }
    if (need_rebind_imgs) {
        GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (st != GL_FRAMEBUFFER_COMPLETE) {
            LOGW("Virtual default FBO incomplete on surf=%llu (%dx%d): 0x%x",
                 (unsigned long long)surf->id, surf->width, surf->height, st);
        }
    }

    if (!ctx->viewport_initialized) {
        glViewport(0, 0, surf->width, surf->height);
        glScissor(0, 0, surf->width, surf->height);
        ctx->viewport_initialized = true;
    }

    /* Restore guest FBO bindings & texture/rbo state */
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, ctx->guest_draw_fbo ? ctx->guest_draw_fbo : ctx->default_fbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, ctx->guest_read_fbo ? ctx->guest_read_fbo : ctx->default_fbo);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)prev_rbo);
}

/* ---------- Ring Reply Helpers (used by gen/gles_server_gen.c and custom ops) ---------- */

static inline void lar_reply_finish(lar_gles_shm_t *shm, int reply_fd, int32_t status, uint64_t u64, uint32_t len) {
    shm->reply_status = status;
    shm->reply_u64 = u64;
    shm->reply_len = len;
    atomic_fetch_add_explicit(&shm->reply_seq, 1u, memory_order_release);
    uint64_t one = 1;
    ssize_t ignored = write(reply_fd, &one, sizeof(one));
    (void)ignored;
}

static inline void lar_reply_ok(lar_gles_shm_t *shm, int reply_fd, uint64_t u64, uint32_t len) {
    lar_reply_finish(shm, reply_fd, 0, u64, len);
}

/* ---------- GL Query Component Count Helpers ---------- */

static uint32_t gl_get_pname_count(GLenum pname) {
    switch (pname) {
    case GL_ALIASED_LINE_WIDTH_RANGE:
    case GL_ALIASED_POINT_SIZE_RANGE:
    case GL_DEPTH_RANGE:
    case GL_MAX_VIEWPORT_DIMS:
    case 0x825D: /* GL_VIEWPORT_BOUNDS_RANGE */
        return 2;
    case GL_BLEND_COLOR:
    case GL_COLOR_CLEAR_VALUE:
    case GL_COLOR_WRITEMASK:
    case GL_SCISSOR_BOX:
    case GL_VIEWPORT:
        return 4;
    case GL_COMPRESSED_TEXTURE_FORMATS: {
        GLint n = 0; glGetIntegerv(GL_NUM_COMPRESSED_TEXTURE_FORMATS, &n);
        return (n > 0 && n <= 256) ? (uint32_t)n : 0u;
    }
    case GL_PROGRAM_BINARY_FORMATS: {
        GLint n = 0; glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &n);
        return (n > 0 && n <= 64) ? (uint32_t)n : 0u;
    }
    case GL_SHADER_BINARY_FORMATS: {
        GLint n = 0; glGetIntegerv(GL_NUM_SHADER_BINARY_FORMATS, &n);
        return (n > 0 && n <= 64) ? (uint32_t)n : 0u;
    }
    default:
        return 1;
    }
}

static uint32_t uniform_type_comps(GLenum type) {
    switch (type) {
    case GL_FLOAT_VEC2: case GL_INT_VEC2: case GL_UNSIGNED_INT_VEC2: case GL_BOOL_VEC2: return 2;
    case GL_FLOAT_VEC3: case GL_INT_VEC3: case GL_UNSIGNED_INT_VEC3: case GL_BOOL_VEC3: return 3;
    case GL_FLOAT_VEC4: case GL_INT_VEC4: case GL_UNSIGNED_INT_VEC4: case GL_BOOL_VEC4:
    case GL_FLOAT_MAT2: return 4;
    case GL_FLOAT_MAT2x3: case GL_FLOAT_MAT3x2: return 6;
    case GL_FLOAT_MAT2x4: case GL_FLOAT_MAT4x2: return 8;
    case GL_FLOAT_MAT3: return 9;
    case GL_FLOAT_MAT3x4: case GL_FLOAT_MAT4x3: return 12;
    case GL_FLOAT_MAT4: return 16;
    default: return 1;
    }
}

static uint32_t lookup_uniform_comps(GLuint program, GLint location) {
    GLint count = 0;
    glGetProgramiv(program, GL_ACTIVE_UNIFORMS, &count);
    for (GLint i = 0; i < count; i++) {
        GLchar name[256];
        GLsizei len = 0;
        GLint sz = 0;
        GLenum ty = 0;
        glGetActiveUniform(program, (GLuint)i, (GLsizei)sizeof(name), &len, &sz, &ty, name);
        GLint loc = glGetUniformLocation(program, name);
        if (loc == location || (loc >= 0 && sz > 1 && location >= loc && location < loc + sz)) {
            return uniform_type_comps(ty);
        }
    }
    return 1;
}

static uint32_t gl_bytes_per_pixel_srv(GLenum format, GLenum type) {
    switch (type) {
    case GL_UNSIGNED_SHORT_5_6_5:
    case GL_UNSIGNED_SHORT_4_4_4_4:
    case GL_UNSIGNED_SHORT_5_5_5_1: return 2;
    case GL_UNSIGNED_INT_2_10_10_10_REV:
    case GL_INT_2_10_10_10_REV:
    case GL_UNSIGNED_INT_10F_11F_11F_REV:
    case GL_UNSIGNED_INT_5_9_9_9_REV:
    case GL_UNSIGNED_INT_24_8: return 4;
    case GL_FLOAT_32_UNSIGNED_INT_24_8_REV: return 8;
    default: break;
    }
    uint32_t comp = 4;
    switch (format) {
    case GL_RED: case GL_RED_INTEGER: case GL_ALPHA: case GL_LUMINANCE:
    case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX: comp = 1; break;
    case GL_RG: case GL_RG_INTEGER: case GL_LUMINANCE_ALPHA: comp = 2; break;
    case GL_RGB: case GL_RGB_INTEGER: comp = 3; break;
    default: comp = 4; break;
    }
    uint32_t bpc = 1;
    switch (type) {
    case GL_BYTE: case GL_UNSIGNED_BYTE: bpc = 1; break;
    case GL_SHORT: case GL_UNSIGNED_SHORT: case GL_HALF_FLOAT: case GL_HALF_FLOAT_OES: bpc = 2; break;
    default: bpc = 4; break;
    }
    return comp * bpc;
}

/*
 * Strict allowlist of OpenGL ES extensions whose entry points (if any) are 100%
 * bridged by gles-bridge. Exposing only (host_driver_extensions ∩ allowlist) prevents
 * regressions on untested GPU drivers (Xclipse/AMD, PowerVR, Tensor, Adreno) that
 * advertise vendor-specific extensions with unbridged entry points.
 */
static bool is_extension_allowed(const char *ext) {
    static const char *const allowed[] = {
        /* EGLImage zero-copy & external textures */
        "GL_OES_EGL_image",
        "GL_OES_EGL_image_external",
        "GL_OES_EGL_image_external_essl3",
        /* Core WebGL / WebRender color, depth, float, sRGB, and texture formats */
        "GL_EXT_color_buffer_float",
        "GL_EXT_color_buffer_half_float",
        "GL_EXT_color_buffer_packed_float",
        "GL_EXT_float_blend",
        "GL_EXT_render_snorm",
        "GL_EXT_sRGB",
        "GL_EXT_sRGB_write_control",
        "GL_EXT_texture_sRGB_decode",
        "GL_EXT_texture_sRGB_R8",
        "GL_EXT_texture_sRGB_RG8",
        "GL_EXT_texture_rg",
        "GL_EXT_texture_norm16",
        "GL_EXT_texture_storage",
        "GL_EXT_texture_format_BGRA8888",
        "GL_EXT_read_format_bgra",
        "GL_EXT_texture_type_2_10_10_10_REV",
        "GL_EXT_texture_filter_anisotropic",
        "GL_EXT_texture_border_clamp",
        "GL_OES_texture_border_clamp",
        "GL_EXT_texture_buffer",
        "GL_OES_texture_buffer",
        "GL_EXT_texture_cube_map_array",
        "GL_OES_texture_cube_map_array",
        "GL_OES_texture_float",
        "GL_OES_texture_float_linear",
        "GL_OES_texture_half_float",
        "GL_OES_texture_half_float_linear",
        "GL_OES_texture_npot",
        "GL_OES_texture_3D",
        "GL_OES_texture_stencil8",
        "GL_OES_texture_storage_multisample_2d_array",
        "GL_OES_depth24",
        "GL_OES_depth32",
        "GL_OES_depth_texture",
        "GL_OES_packed_depth_stencil",
        "GL_OES_rgb8_rgba8",
        "GL_ARM_rgba8",
        "GL_OES_required_internalformat",
        "GL_OES_fbo_render_mipmap",
        /* Compressed texture formats (no extra entry points) */
        "GL_OES_compressed_ETC1_RGB8_texture",
        "GL_KHR_texture_compression_astc_ldr",
        "GL_KHR_texture_compression_astc_hdr",
        "GL_KHR_texture_compression_astc_sliced_3d",
        "GL_EXT_texture_compression_s3tc",
        "GL_EXT_texture_compression_s3tc_srgb",
        "GL_EXT_texture_compression_rgtc",
        "GL_EXT_texture_compression_bptc",
        /* Vertex / draw / query / buffer / framebuffer / sync extensions bridged 100% */
        "GL_OES_element_index_uint",
        "GL_OES_vertex_array_object",
        "GL_OES_vertex_half_float",
        "GL_OES_mapbuffer",
        "GL_EXT_map_buffer_range",
        "GL_EXT_unpack_subimage",
        "GL_EXT_discard_framebuffer",
        "GL_EXT_draw_buffers",
        "GL_EXT_draw_buffers_indexed",
        "GL_OES_draw_buffers_indexed",
        "GL_EXT_instanced_arrays",
        "GL_EXT_occlusion_query_boolean",
        "GL_EXT_disjoint_timer_query",
        "GL_EXT_copy_image",
        "GL_OES_copy_image",
        "GL_OES_get_program_binary",
        "GL_OES_surfaceless_context",
        "GL_NV_read_buffer",
        "GL_NV_read_depth",
        "GL_NV_read_stencil",
        "GL_NV_read_depth_stencil",
        "GL_NV_pixel_buffer_object",
        /* Shaders, blending, robustness, debug (all entry points bridged or no-op) */
        "GL_OES_standard_derivatives",
        "GL_EXT_frag_depth",
        "GL_EXT_shader_texture_lod",
        "GL_EXT_shadow_samplers",
        "GL_EXT_blend_minmax",
        "GL_EXT_shader_io_blocks",
        "GL_OES_shader_io_blocks",
        "GL_EXT_gpu_shader5",
        "GL_OES_gpu_shader5",
        "GL_OES_sample_shading",
        "GL_OES_sample_variables",
        "GL_OES_shader_multisample_interpolation",
        "GL_OES_shader_image_atomic",
        "GL_EXT_primitive_bounding_box",
        "GL_OES_primitive_bounding_box",
        "GL_KHR_blend_equation_advanced",
        "GL_KHR_blend_equation_advanced_coherent",
        "GL_KHR_debug",
        "GL_EXT_debug_marker",
        "GL_KHR_robustness",
        "GL_EXT_robustness",
        "GL_KHR_no_error",
        "GL_EXT_clip_cull_distance",
        "GL_EXT_multisample_compatibility",
        NULL
    };
    for (int i = 0; allowed[i]; i++) {
        if (strcmp(ext, allowed[i]) == 0) return true;
    }
    return false;
}

static uint32_t build_filtered_extensions(char *out_buf, size_t cap, const char **out_list, uint32_t max_list) {
    GLint total = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &total);
    uint32_t kept = 0;
    size_t pos = 0;
    if (out_buf && cap > 0) out_buf[0] = '\0';
    for (GLint i = 0; i < total; i++) {
        const char *e = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
        if (!e || !e[0] || !is_extension_allowed(e)) continue;
        if (out_list && kept < max_list) out_list[kept] = e;
        if (out_buf && cap > 0) {
            size_t l = strlen(e);
            if (pos + l + 2 < cap) {
                if (pos > 0) out_buf[pos++] = ' ';
                memcpy(out_buf + pos, e, l);
                pos += l;
                out_buf[pos] = '\0';
            }
        }
        kept++;
    }
    return kept;
}

/* ---------- Worker Thread per Guest Thread Connection ---------- */

typedef struct {
    int sock_fd;
    int mem_fd;
    int kick_fd;
    int reply_fd;
    lar_gles_shm_t *shm;
    uint32_t client_pid;
    uint32_t client_tid;

    host_context_t *cur_ctx;
    host_surface_t *cur_draw;
    host_surface_t *cur_read;
} worker_t;

static void dispatch_cmd(worker_t *w, uint16_t op, uint16_t flags, const uint8_t *payload, uint32_t plen) {
    lar_gles_shm_t *shm = w->shm;
    int reply_fd = w->reply_fd;
    (void)flags;

    switch (op) {
    case LAR_OP_NOP:
    case LAR_OP_WRAP:
        break;

    /* ========== EGL Management ========== */

    case LAR_OP_EGL_INIT: {
        bool ok = init_android_egl();
        lar_reply_finish(shm, reply_fd, ok ? 0 : -1, 0, 0);
        break;
    }

    case LAR_OP_EGL_GET_CONFIGS: {
        init_android_egl();
        uint32_t bytes = (uint32_t)g_config_count * (uint32_t)sizeof(lar_egl_config_info_t);
        if (bytes > LAR_GLES_REPLY_BUF_SIZE) bytes = 0;
        for (int i = 0; i < g_config_count; i++) {
            memcpy(shm->reply_data + (size_t)i * sizeof(lar_egl_config_info_t),
                   &g_configs[i].info, sizeof(lar_egl_config_info_t));
        }
        lar_reply_ok(shm, reply_fd, (uint64_t)g_config_count, bytes);
        break;
    }

    case LAR_OP_EGL_CREATE_CONTEXT: {
        struct __attribute__((packed)) {
            uint32_t config_id;
            int32_t major;
            int32_t minor;
            uint64_t share_host_ctx;
        } req;
        if (plen < sizeof(req)) { lar_reply_finish(shm, reply_fd, -1, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        init_android_egl();

        pthread_mutex_lock(&g_obj_lock);
        EGLConfig cfg = lookup_egl_config(req.config_id);
        host_context_t *share = find_ctx_locked(req.share_host_ctx);
        EGLContext share_egl = share ? share->egl_ctx : EGL_NO_CONTEXT;
        int maj = req.major >= 2 ? req.major : 3;
        int min = req.minor >= 0 ? req.minor : 0;
        EGLint attrs[7];
        int ai = 0;
        attrs[ai++] = EGL_CONTEXT_MAJOR_VERSION;
        attrs[ai++] = maj;
        if (maj >= 3) {
            attrs[ai++] = EGL_CONTEXT_MINOR_VERSION;
            attrs[ai++] = min;
        }
        attrs[ai++] = EGL_NONE;
        EGLContext ectx = eglCreateContext(g_dpy, cfg, share_egl, attrs);
        if (ectx == EGL_NO_CONTEXT && maj >= 3) {
            EGLint fb[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
            ectx = eglCreateContext(g_dpy, cfg, share_egl, fb);
        }
        if (ectx == EGL_NO_CONTEXT) {
            EGLint fb2[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
            ectx = eglCreateContext(g_dpy, cfg, share_egl, fb2);
        }
        if (ectx == EGL_NO_CONTEXT) {
            LOGE("eglCreateContext(v%d.%d, share=%llu) failed: 0x%x",
                 maj, min, (unsigned long long)req.share_host_ctx, eglGetError());
            pthread_mutex_unlock(&g_obj_lock);
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        host_context_t *hc = (host_context_t *)calloc(1, sizeof(*hc));
        hc->id = ++g_next_id;
        hc->egl_ctx = ectx;
        if (!g_has_surfaceless) {
            EGLint pattrs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
            hc->dummy_pbuf = eglCreatePbufferSurface(g_dpy, cfg, pattrs);
        }
        int slot = -1;
        for (int i = 0; i < MAX_CTX_OBJ; i++) {
            if (!g_ctxs[i]) { g_ctxs[i] = hc; slot = i; break; }
        }
        uint64_t cid = (slot >= 0) ? hc->id : 0;
        if (slot < 0) {
            eglDestroyContext(g_dpy, ectx);
            free(hc);
        }
        pthread_mutex_unlock(&g_obj_lock);
        lar_reply_finish(shm, reply_fd, cid ? 0 : -1, cid, 0);
        break;
    }

    case LAR_OP_EGL_DESTROY_CONTEXT: {
        uint64_t cid = 0;
        if (plen >= sizeof(cid)) memcpy(&cid, payload, sizeof(cid));
        pthread_mutex_lock(&g_obj_lock);
        for (int i = 0; i < MAX_CTX_OBJ; i++) {
            if (g_ctxs[i] && g_ctxs[i]->id == cid) {
                host_context_t *hc = g_ctxs[i];
                /* Per EGL 1.5 spec §3.7.2: if the context is currently bound to a thread,
                 * eglDestroyContext marks it for deletion and keeps it current until unbound.
                 * Native Android eglDestroyContext implements this exact deferred destruction! */
                eglDestroyContext(g_dpy, hc->egl_ctx);
                if (w->cur_ctx != hc) {
                    g_ctxs[i] = NULL;
                    if (hc->dummy_pbuf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, hc->dummy_pbuf);
                    free(hc);
                }
                break;
            }
        }
        pthread_mutex_unlock(&g_obj_lock);
        lar_reply_ok(shm, reply_fd, 1, 0);
        break;
    }

    case LAR_OP_EGL_CREATE_WINDOW_SURFACE: {
        struct __attribute__((packed)) {
            uint32_t config_id;
            int32_t width;
            int32_t height;
            int32_t depth_size;
            int32_t stencil_size;
            int32_t alpha_size;
        } req;
        if (plen < sizeof(req)) { lar_reply_finish(shm, reply_fd, -1, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        init_android_egl();

        host_surface_t *s = (host_surface_t *)calloc(1, sizeof(*s));
        pthread_mutex_lock(&g_obj_lock);
        s->id = ++g_next_id;
        s->is_pbuffer = false;
        s->width = req.width > 0 ? req.width : 1;
        s->height = req.height > 0 ? req.height : 1;
        s->depth_size = req.depth_size;
        s->stencil_size = req.stencil_size;
        s->alpha_size = req.alpha_size;
        int slot = -1;
        for (int i = 0; i < MAX_SURF_OBJ; i++) {
            if (!g_surfs[i]) { g_surfs[i] = s; slot = i; break; }
        }
        pthread_mutex_unlock(&g_obj_lock);
        if (slot < 0) {
            free(s);
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        if (!alloc_surface_ahbs(s, s->width, s->height)) {
            pthread_mutex_lock(&g_obj_lock);
            g_surfs[slot] = NULL;
            pthread_mutex_unlock(&g_obj_lock);
            free(s);
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        lar_reply_ok(shm, reply_fd, s->id, 0);
        break;
    }

    case LAR_OP_EGL_CREATE_PBUFFER_SURFACE: {
        struct __attribute__((packed)) {
            uint32_t config_id;
            int32_t width;
            int32_t height;
        } req;
        if (plen < sizeof(req)) { lar_reply_finish(shm, reply_fd, -1, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        init_android_egl();
        EGLConfig cfg = lookup_egl_config(req.config_id);
        EGLint pattrs[] = {
            EGL_WIDTH, req.width > 0 ? req.width : 1,
            EGL_HEIGHT, req.height > 0 ? req.height : 1,
            EGL_NONE
        };
        EGLSurface pbuf = eglCreatePbufferSurface(g_dpy, cfg, pattrs);
        if (pbuf == EGL_NO_SURFACE) {
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        host_surface_t *s = (host_surface_t *)calloc(1, sizeof(*s));
        pthread_mutex_lock(&g_obj_lock);
        s->id = ++g_next_id;
        s->is_pbuffer = true;
        s->width = req.width > 0 ? req.width : 1;
        s->height = req.height > 0 ? req.height : 1;
        s->pbuf = pbuf;
        int slot = -1;
        for (int i = 0; i < MAX_SURF_OBJ; i++) {
            if (!g_surfs[i]) { g_surfs[i] = s; slot = i; break; }
        }
        pthread_mutex_unlock(&g_obj_lock);
        if (slot < 0) {
            eglDestroySurface(g_dpy, pbuf);
            free(s);
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        lar_reply_ok(shm, reply_fd, s->id, 0);
        break;
    }

    case LAR_OP_EGL_DESTROY_SURFACE: {
        uint64_t sid = 0;
        if (plen >= sizeof(sid)) memcpy(&sid, payload, sizeof(sid));
        host_surface_t *victim = NULL;
        pthread_mutex_lock(&g_obj_lock);
        for (int i = 0; i < MAX_SURF_OBJ; i++) {
            if (g_surfs[i] && g_surfs[i]->id == sid) {
                victim = g_surfs[i];
                g_surfs[i] = NULL;
                break;
            }
        }
        pthread_mutex_unlock(&g_obj_lock);
        if (victim) {
            if (w->cur_draw == victim) w->cur_draw = NULL;
            if (w->cur_read == victim) w->cur_read = NULL;
            if (victim->is_pbuffer && victim->pbuf != EGL_NO_SURFACE) {
                eglDestroySurface(g_dpy, victim->pbuf);
            } else {
                free_surface_ahbs(victim);
            }
            free(victim);
        }
        lar_reply_ok(shm, reply_fd, 1, 0);
        break;
    }

    case LAR_OP_EGL_RESIZE_SURFACE: {
        struct __attribute__((packed)) {
            uint64_t surf_id;
            int32_t width;
            int32_t height;
        } req;
        if (plen < sizeof(req)) break;
        memcpy(&req, payload, sizeof(req));
        pthread_mutex_lock(&g_obj_lock);
        host_surface_t *s = find_surf_locked(req.surf_id);
        pthread_mutex_unlock(&g_obj_lock);
        if (s && !s->is_pbuffer && (s->width != req.width || s->height != req.height)) {
            alloc_surface_ahbs(s, req.width, req.height);
            if (w->cur_ctx && w->cur_draw == s) {
                bind_window_surface_to_ctx(w->cur_ctx, s);
            }
        }
        break;
    }

    case LAR_OP_EGL_MAKE_CURRENT: {
        struct __attribute__((packed)) {
            uint64_t draw_id;
            uint64_t read_id;
            uint64_t ctx_id;
        } req;
        if (plen < sizeof(req)) { lar_reply_finish(shm, reply_fd, -1, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        if (req.ctx_id == 0) {
            eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            w->cur_ctx = NULL;
            w->cur_draw = NULL;
            w->cur_read = NULL;
            lar_reply_ok(shm, reply_fd, 1, 0);
            break;
        }
        pthread_mutex_lock(&g_obj_lock);
        host_context_t *ctx = find_ctx_locked(req.ctx_id);
        host_surface_t *ds = find_surf_locked(req.draw_id);
        host_surface_t *rs = find_surf_locked(req.read_id);
        pthread_mutex_unlock(&g_obj_lock);
        if (!ctx) {
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        EGLSurface edraw = (ds && ds->is_pbuffer) ? ds->pbuf : (g_has_surfaceless ? EGL_NO_SURFACE : ctx->dummy_pbuf);
        EGLSurface eread = (rs && rs->is_pbuffer) ? rs->pbuf : edraw;
        if (!eglMakeCurrent(g_dpy, edraw, eread, ctx->egl_ctx)) {
            LOGE("eglMakeCurrent(ctx=%llu) failed: 0x%x", (unsigned long long)ctx->id, eglGetError());
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        w->cur_ctx = ctx;
        w->cur_draw = ds;
        w->cur_read = rs;
        if (ds && !ds->is_pbuffer) {
            bind_window_surface_to_ctx(ctx, ds);
        }
        lar_reply_ok(shm, reply_fd, 1, 0);
        break;
    }

    case LAR_OP_EGL_SWAP_BUFFERS: {
        struct __attribute__((packed)) {
            uint64_t surf_id;
            int32_t next_width;
            int32_t next_height;
        } req;
        if (plen < sizeof(req)) { lar_reply_finish(shm, reply_fd, -1, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        pthread_mutex_lock(&g_obj_lock);
        host_surface_t *s = find_surf_locked(req.surf_id);
        pthread_mutex_unlock(&g_obj_lock);
        if (!s || s->is_pbuffer) {
            lar_egl_swap_reply_t rep = { 0, 0, 0, 0, 0 };
            memcpy(shm->reply_data, &rep, sizeof(rep));
            lar_reply_ok(shm, reply_fd, 0, sizeof(rep));
            break;
        }

        int presented_slot = s->slot;
        uint64_t tok = s->ahb_token[presented_slot];
        uint32_t pres_w = (uint32_t)s->width;
        uint32_t pres_h = (uint32_t)s->height;
        uint32_t gen = ++s->swap_gen;

        /* Export native Android GPU fence (zero CPU stall!) */
        int fence_fd = -1;
        if (g_has_native_fence && g_eglCreateSyncKHR && g_eglDupNativeFenceFDANDROID && g_eglDestroySyncKHR) {
            EGLSyncKHR sync = g_eglCreateSyncKHR(g_dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
            glFlush();
            if (sync != EGL_NO_SYNC_KHR) {
                fence_fd = g_eglDupNativeFenceFDANDROID(g_dpy, sync);
                g_eglDestroySyncKHR(g_dpy, sync);
            }
        } else {
            glFinish();
        }
        if (tok) {
            ahb_set_fence(tok, gen, fence_fd);
        } else if (fence_fd >= 0) {
            close(fence_fd);
        }

        /* Advance to next triple-buffer slot (or reallocate if window resized) */
        if (req.next_width > 0 && req.next_height > 0 &&
            (req.next_width != s->width || req.next_height != s->height)) {
            alloc_surface_ahbs(s, req.next_width, req.next_height);
        } else {
            s->slot = (s->slot + 1) % LAR_SURF_SLOTS;
        }
        if (w->cur_ctx && w->cur_draw == s) {
            bind_window_surface_to_ctx(w->cur_ctx, s);
        }

        /* GL FBO 0 is bottom-up, so bit0 (flip_y) = 1; bit1 (opaque) if alpha_size == 0 */
        lar_egl_swap_reply_t rep = {
            .ahb_token = tok,
            .width = pres_w,
            .height = pres_h,
            .generation = gen,
            .flags = 1u | (s->alpha_size == 0 ? 2u : 0u),
        };
        memcpy(shm->reply_data, &rep, sizeof(rep));
        lar_reply_ok(shm, reply_fd, tok, sizeof(rep));
        break;
    }

    case LAR_OP_EGL_CREATE_IMAGE_GL_TEX2D: {
        struct __attribute__((packed)) {
            uint64_t ctx_id;
            uint32_t tex_id;
            int32_t level;
        } req;
        if (plen < sizeof(req) || !g_eglCreateImageKHR) {
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        memcpy(&req, payload, sizeof(req));
        EGLContext ectx = EGL_NO_CONTEXT;
        if (req.ctx_id) {
            pthread_mutex_lock(&g_obj_lock);
            host_context_t *hc = find_ctx_locked(req.ctx_id);
            if (hc) ectx = hc->egl_ctx;
            pthread_mutex_unlock(&g_obj_lock);
        } else if (w->cur_ctx) {
            ectx = w->cur_ctx->egl_ctx;
        }
        if (ectx == EGL_NO_CONTEXT) {
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        EGLint attrs[] = {
            EGL_GL_TEXTURE_LEVEL_KHR, req.level,
            EGL_IMAGE_PRESERVED_KHR, EGL_TRUE,
            EGL_NONE
        };
        EGLImageKHR img = g_eglCreateImageKHR(
            g_dpy, ectx, EGL_GL_TEXTURE_2D_KHR,
            (EGLClientBuffer)(uintptr_t)req.tex_id, attrs);
        if (img == EGL_NO_IMAGE_KHR) {
            EGLint fb[] = { EGL_NONE };
            img = g_eglCreateImageKHR(
                g_dpy, ectx, EGL_GL_TEXTURE_2D_KHR,
                (EGLClientBuffer)(uintptr_t)req.tex_id, fb);
        }
        if (img == EGL_NO_IMAGE_KHR) {
            LOGW("eglCreateImageKHR(GL_TEXTURE_2D tex=%u lvl=%d) failed: 0x%x",
                 req.tex_id, req.level, eglGetError());
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
            break;
        }
        uint64_t id = store_egl_image(img);
        static int s_img_log_count = 0;
        if (s_img_log_count < 8) {
            s_img_log_count++;
            LOGI("ZERO-COPY eglCreateImageKHR(GL_TEXTURE_2D tex=%u) -> id=%llu (WebGL SurfaceFactory_EGLImage!)",
                 req.tex_id, (unsigned long long)id);
        }
        lar_reply_ok(shm, reply_fd, id, 0);
        break;
    }

    case LAR_OP_EGL_DESTROY_IMAGE: {
        uint64_t id = 0;
        if (plen >= sizeof(id)) memcpy(&id, payload, sizeof(id));
        EGLImageKHR img = remove_egl_image(id);
        if (img != EGL_NO_IMAGE_KHR && g_eglDestroyImageKHR) {
            g_eglDestroyImageKHR(g_dpy, img);
        }
        break;
    }

    case LAR_OP_EGL_CREATE_SYNC: {
        uint32_t ty = EGL_SYNC_FENCE_KHR;
        if (plen >= sizeof(ty)) memcpy(&ty, payload, sizeof(ty));
        EGLSyncKHR s = g_eglCreateSyncKHR ? g_eglCreateSyncKHR(g_dpy, ty, NULL) : EGL_NO_SYNC_KHR;
        uint64_t id = (s != EGL_NO_SYNC_KHR) ? store_esync(s) : 0;
        lar_reply_ok(shm, reply_fd, id, 0);
        break;
    }

    case LAR_OP_EGL_DESTROY_SYNC: {
        uint64_t id = 0;
        if (plen >= sizeof(id)) memcpy(&id, payload, sizeof(id));
        EGLSyncKHR s = remove_esync(id);
        if (s != EGL_NO_SYNC_KHR && g_eglDestroySyncKHR) {
            g_eglDestroySyncKHR(g_dpy, s);
        }
        break;
    }

    case LAR_OP_EGL_CLIENT_WAIT_SYNC: {
        struct __attribute__((packed)) { uint64_t id; int32_t flags; uint64_t timeout; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, EGL_CONDITION_SATISFIED_KHR, 0); break; }
        memcpy(&req, payload, sizeof(req));
        EGLSyncKHR s = lookup_esync(req.id);
        EGLint r = (s != EGL_NO_SYNC_KHR && g_eglClientWaitSyncKHR)
            ? g_eglClientWaitSyncKHR(g_dpy, s, req.flags, req.timeout)
            : EGL_CONDITION_SATISFIED_KHR;
        lar_reply_ok(shm, reply_fd, (uint64_t)(int64_t)r, 0);
        break;
    }

    case LAR_OP_EGL_WAIT_SYNC: {
        struct __attribute__((packed)) { uint64_t id; int32_t flags; } req;
        if (plen < sizeof(req)) break;
        memcpy(&req, payload, sizeof(req));
        EGLSyncKHR s = lookup_esync(req.id);
        if (s != EGL_NO_SYNC_KHR && g_eglWaitSyncKHR) {
            g_eglWaitSyncKHR(g_dpy, s, req.flags);
        }
        break;
    }

    case LAR_OP_EGL_GET_SYNC_ATTRIB: {
        struct __attribute__((packed)) { uint64_t id; int32_t attr; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, EGL_SIGNALED_KHR, 0); break; }
        memcpy(&req, payload, sizeof(req));
        EGLSyncKHR s = lookup_esync(req.id);
        EGLint val = EGL_SIGNALED_KHR;
        if (s != EGL_NO_SYNC_KHR && g_eglGetSyncAttribKHR) {
            g_eglGetSyncAttribKHR(g_dpy, s, req.attr, &val);
        }
        lar_reply_ok(shm, reply_fd, (uint64_t)(int64_t)val, 0);
        break;
    }

    /* ========== Custom & Stateful GLES 3.2 Opcodes ========== */

    case LAR_OP_GL_BIND_BUFFER: {
        struct __attribute__((packed)) { uint32_t target; uint32_t buffer; } a;
        if (plen >= sizeof(a)) { memcpy(&a, payload, sizeof(a)); glBindBuffer(a.target, a.buffer); }
        break;
    }
    case LAR_OP_GL_DELETE_BUFFERS: {
        int32_t n = 0;
        if (plen >= 4) {
            memcpy(&n, payload, 4);
            if (n > 0 && 4u + (uint32_t)n * 4u <= plen) {
                glDeleteBuffers((GLsizei)n, (const GLuint *)(payload + 4));
            }
        }
        break;
    }
    case LAR_OP_GL_BIND_VERTEX_ARRAY: {
        uint32_t arr = 0;
        if (plen >= 4) { memcpy(&arr, payload, 4); glBindVertexArray(arr); }
        break;
    }
    case LAR_OP_GL_DELETE_VERTEX_ARRAYS: {
        int32_t n = 0;
        if (plen >= 4) {
            memcpy(&n, payload, 4);
            if (n > 0 && 4u + (uint32_t)n * 4u <= plen) {
                glDeleteVertexArrays(n, (const GLuint *)(payload + 4));
            }
        }
        break;
    }
    case LAR_OP_GL_ENABLE_VERTEX_ATTRIB_ARRAY: {
        uint32_t idx = 0;
        if (plen >= 4) { memcpy(&idx, payload, 4); glEnableVertexAttribArray(idx); }
        break;
    }
    case LAR_OP_GL_DISABLE_VERTEX_ATTRIB_ARRAY: {
        uint32_t idx = 0;
        if (plen >= 4) { memcpy(&idx, payload, 4); glDisableVertexAttribArray(idx); }
        break;
    }
    case LAR_OP_GL_VERTEX_ATTRIB_DIVISOR: {
        struct __attribute__((packed)) { uint32_t idx; uint32_t div; } a;
        if (plen >= sizeof(a)) { memcpy(&a, payload, sizeof(a)); glVertexAttribDivisor(a.idx, a.div); }
        break;
    }
    case LAR_OP_GL_PIXEL_STOREI: {
        struct __attribute__((packed)) { uint32_t pname; int32_t param; } a;
        if (plen >= sizeof(a)) { memcpy(&a, payload, sizeof(a)); glPixelStorei(a.pname, a.param); }
        break;
    }

    case LAR_OP_GL_VERTEX_ATTRIB_POINTER: {
        struct __attribute__((packed)) {
            uint32_t index; int32_t size; uint32_t type; uint8_t normalized; int32_t stride; uint64_t offset;
        } a;
        if (plen >= sizeof(a)) {
            memcpy(&a, payload, sizeof(a));
            glVertexAttribPointer(a.index, a.size, a.type, a.normalized, a.stride, (const void *)(uintptr_t)a.offset);
        }
        break;
    }
    case LAR_OP_GL_VERTEX_ATTRIB_I_POINTER: {
        struct __attribute__((packed)) {
            uint32_t index; int32_t size; uint32_t type; int32_t stride; uint64_t offset;
        } a;
        if (plen >= sizeof(a)) {
            memcpy(&a, payload, sizeof(a));
            glVertexAttribIPointer(a.index, a.size, a.type, a.stride, (const void *)(uintptr_t)a.offset);
        }
        break;
    }
    case LAR_OP_GL_CLIENT_ARRAY_UPLOAD: {
        struct __attribute__((packed)) {
            uint32_t index; int32_t size; uint32_t type; uint8_t normalized; uint8_t is_int; int32_t stride; uint32_t bytes;
        } hdr;
        if (plen < sizeof(hdr) || !w->cur_ctx) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.index >= 16 || sizeof(hdr) + hdr.bytes > plen) break;
        GLint prev_vbo = 0;
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
        if (!w->cur_ctx->client_vbo[hdr.index]) glGenBuffers(1, &w->cur_ctx->client_vbo[hdr.index]);
        glBindBuffer(GL_ARRAY_BUFFER, w->cur_ctx->client_vbo[hdr.index]);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)hdr.bytes, payload + sizeof(hdr), GL_STREAM_DRAW);
        if (hdr.is_int) {
            glVertexAttribIPointer(hdr.index, hdr.size, hdr.type, hdr.stride, (const void *)0);
        } else {
            glVertexAttribPointer(hdr.index, hdr.size, hdr.type, hdr.normalized, hdr.stride, (const void *)0);
        }
        glBindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
        break;
    }
    case LAR_OP_GL_CLIENT_INDEX_DRAW: {
        struct __attribute__((packed)) {
            uint32_t mode; int32_t count; uint32_t type; int32_t inst; uint32_t ibytes;
        } hdr;
        if (plen < sizeof(hdr) || !w->cur_ctx) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (sizeof(hdr) + hdr.ibytes > plen) break;
        GLint prev_ibo = 0;
        glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prev_ibo);
        if (!w->cur_ctx->client_ibo) glGenBuffers(1, &w->cur_ctx->client_ibo);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, w->cur_ctx->client_ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, (GLsizeiptr)hdr.ibytes, payload + sizeof(hdr), GL_STREAM_DRAW);
        if (hdr.inst > 1) {
            glDrawElementsInstanced(hdr.mode, hdr.count, hdr.type, (const void *)0, hdr.inst);
        } else {
            glDrawElements(hdr.mode, hdr.count, hdr.type, (const void *)0);
        }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)prev_ibo);
        break;
    }
    case LAR_OP_GL_DRAW_ARRAYS: {
        struct __attribute__((packed)) { uint32_t mode; int32_t first; int32_t count; } a;
        if (plen >= sizeof(a)) { memcpy(&a, payload, sizeof(a)); glDrawArrays(a.mode, a.first, a.count); }
        break;
    }
    case LAR_OP_GL_DRAW_ARRAYS_INSTANCED: {
        struct __attribute__((packed)) { uint32_t mode; int32_t first; int32_t count; int32_t inst; } a;
        if (plen >= sizeof(a)) { memcpy(&a, payload, sizeof(a)); glDrawArraysInstanced(a.mode, a.first, a.count, a.inst); }
        break;
    }
    case LAR_OP_GL_DRAW_ELEMENTS: {
        struct __attribute__((packed)) { uint32_t mode; int32_t count; uint32_t type; uint64_t offset; } a;
        if (plen >= sizeof(a)) { memcpy(&a, payload, sizeof(a)); glDrawElements(a.mode, a.count, a.type, (const void *)(uintptr_t)a.offset); }
        break;
    }
    case LAR_OP_GL_DRAW_ELEMENTS_INSTANCED: {
        struct __attribute__((packed)) { uint32_t mode; int32_t count; uint32_t type; uint64_t offset; int32_t inst; } a;
        if (plen >= sizeof(a)) { memcpy(&a, payload, sizeof(a)); glDrawElementsInstanced(a.mode, a.count, a.type, (const void *)(uintptr_t)a.offset, a.inst); }
        break;
    }
    case LAR_OP_GL_DRAW_RANGE_ELEMENTS: {
        struct __attribute__((packed)) { uint32_t mode; uint32_t start; uint32_t end; int32_t count; uint32_t type; uint64_t offset; } a;
        if (plen >= sizeof(a)) { memcpy(&a, payload, sizeof(a)); glDrawRangeElements(a.mode, a.start, a.end, a.count, a.type, (const void *)(uintptr_t)a.offset); }
        break;
    }

    case LAR_OP_GL_BUFFER_DATA: {
        struct __attribute__((packed)) { uint32_t target; int64_t size; uint32_t usage; uint8_t has_data; } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        const void *data = (hdr.has_data && sizeof(hdr) + (uint64_t)hdr.size <= plen) ? (payload + sizeof(hdr)) : NULL;
        glBufferData(hdr.target, (GLsizeiptr)hdr.size, data, hdr.usage);
        break;
    }
    case LAR_OP_GL_BUFFER_SUB_DATA: {
        struct __attribute__((packed)) { uint32_t target; int64_t offset; int64_t size; } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.size > 0 && sizeof(hdr) + (uint64_t)hdr.size <= plen) {
            glBufferSubData(hdr.target, (GLintptr)hdr.offset, (GLsizeiptr)hdr.size, payload + sizeof(hdr));
        }
        break;
    }
    case LAR_OP_GL_READ_BUFFER_DATA: {
        struct __attribute__((packed)) { uint32_t target; int64_t offset; uint32_t size; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        uint32_t sz = req.size > LAR_GLES_REPLY_BUF_SIZE ? LAR_GLES_REPLY_BUF_SIZE : req.size;
        void *mapped = glMapBufferRange(req.target, (GLintptr)req.offset, (GLsizeiptr)sz, GL_MAP_READ_BIT);
        if (mapped) {
            memcpy(shm->reply_data, mapped, sz);
            glUnmapBuffer(req.target);
            lar_reply_ok(shm, reply_fd, sz, sz);
        } else {
            lar_reply_ok(shm, reply_fd, 0, 0);
        }
        break;
    }

    case LAR_OP_GL_TEX_IMAGE_2D: {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t internalformat;
            int32_t width; int32_t height; int32_t border;
            uint32_t format; uint32_t type; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.is_pbo) {
            GLint cur_pbo = 0;
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &cur_pbo);
            if (cur_pbo != 0) {
                glTexImage2D(hdr.target, hdr.level, hdr.internalformat, hdr.width, hdr.height, hdr.border,
                             hdr.format, hdr.type, (const void *)(uintptr_t)hdr.pbo_off);
            } else {
                LOGW("Ignoring glTexImage2D(is_pbo=1) with no PBO bound (off=0x%llx)", (unsigned long long)hdr.pbo_off);
            }
        } else if (!hdr.has_data) {
            glTexImage2D(hdr.target, hdr.level, hdr.internalformat, hdr.width, hdr.height, hdr.border,
                         hdr.format, hdr.type, NULL);
        } else {
            GLint ua=4, url=0, usp=0, usr=0;
            glGetIntegerv(GL_UNPACK_ALIGNMENT, &ua);
            glGetIntegerv(GL_UNPACK_ROW_LENGTH, &url);
            glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &usp);
            glGetIntegerv(GL_UNPACK_SKIP_ROWS, &usr);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
            glTexImage2D(hdr.target, hdr.level, hdr.internalformat, hdr.width, hdr.height, hdr.border,
                         hdr.format, hdr.type, payload + sizeof(hdr));
            glPixelStorei(GL_UNPACK_ALIGNMENT, ua);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, url);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, usp);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, usr);
        }
        break;
    }

    case LAR_OP_GL_TEX_SUB_IMAGE_2D: {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t xoff; int32_t yoff;
            int32_t width; int32_t height; uint32_t format; uint32_t type;
            uint8_t is_pbo; uint64_t pbo_off;
        } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.is_pbo) {
            GLint cur_pbo = 0;
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &cur_pbo);
            if (cur_pbo != 0) {
                glTexSubImage2D(hdr.target, hdr.level, hdr.xoff, hdr.yoff, hdr.width, hdr.height,
                                hdr.format, hdr.type, (const void *)(uintptr_t)hdr.pbo_off);
            } else {
                LOGW("Ignoring glTexSubImage2D(is_pbo=1) with no PBO bound (off=0x%llx)", (unsigned long long)hdr.pbo_off);
            }
        } else {
            GLint ua=4, url=0, usp=0, usr=0;
            glGetIntegerv(GL_UNPACK_ALIGNMENT, &ua);
            glGetIntegerv(GL_UNPACK_ROW_LENGTH, &url);
            glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &usp);
            glGetIntegerv(GL_UNPACK_SKIP_ROWS, &usr);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
            glTexSubImage2D(hdr.target, hdr.level, hdr.xoff, hdr.yoff, hdr.width, hdr.height,
                            hdr.format, hdr.type, payload + sizeof(hdr));
            glPixelStorei(GL_UNPACK_ALIGNMENT, ua);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, url);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, usp);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, usr);
        }
        break;
    }

    case LAR_OP_GL_TEX_IMAGE_3D: {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t internalformat;
            int32_t width; int32_t height; int32_t depth; int32_t border;
            uint32_t format; uint32_t type; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.is_pbo) {
            GLint cur_pbo = 0;
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &cur_pbo);
            if (cur_pbo != 0) {
                glTexImage3D(hdr.target, hdr.level, hdr.internalformat, hdr.width, hdr.height, hdr.depth,
                             hdr.border, hdr.format, hdr.type, (const void *)(uintptr_t)hdr.pbo_off);
            } else {
                LOGW("Ignoring glTexImage3D(is_pbo=1) with no PBO bound (off=0x%llx)", (unsigned long long)hdr.pbo_off);
            }
        } else if (!hdr.has_data) {
            glTexImage3D(hdr.target, hdr.level, hdr.internalformat, hdr.width, hdr.height, hdr.depth,
                         hdr.border, hdr.format, hdr.type, NULL);
        } else {
            GLint ua=4, url=0, usp=0, usr=0, uih=0, usi=0;
            glGetIntegerv(GL_UNPACK_ALIGNMENT, &ua);
            glGetIntegerv(GL_UNPACK_ROW_LENGTH, &url);
            glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &usp);
            glGetIntegerv(GL_UNPACK_SKIP_ROWS, &usr);
            glGetIntegerv(GL_UNPACK_IMAGE_HEIGHT, &uih);
            glGetIntegerv(GL_UNPACK_SKIP_IMAGES, &usi);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
            glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
            glPixelStorei(GL_UNPACK_SKIP_IMAGES, 0);
            glTexImage3D(hdr.target, hdr.level, hdr.internalformat, hdr.width, hdr.height, hdr.depth,
                         hdr.border, hdr.format, hdr.type, payload + sizeof(hdr));
            glPixelStorei(GL_UNPACK_ALIGNMENT, ua);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, url);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, usp);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, usr);
            glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, uih);
            glPixelStorei(GL_UNPACK_SKIP_IMAGES, usi);
        }
        break;
    }

    case LAR_OP_GL_TEX_SUB_IMAGE_3D: {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t zoff;
            int32_t width; int32_t height; int32_t depth; uint32_t format; uint32_t type;
            uint8_t is_pbo; uint64_t pbo_off;
        } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.is_pbo) {
            GLint cur_pbo = 0;
            glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &cur_pbo);
            if (cur_pbo != 0) {
                glTexSubImage3D(hdr.target, hdr.level, hdr.xoff, hdr.yoff, hdr.zoff,
                                hdr.width, hdr.height, hdr.depth, hdr.format, hdr.type,
                                (const void *)(uintptr_t)hdr.pbo_off);
            } else {
                LOGW("Ignoring glTexSubImage3D(is_pbo=1) with no PBO bound (off=0x%llx)", (unsigned long long)hdr.pbo_off);
            }
        } else {
            GLint ua=4, url=0, usp=0, usr=0, uih=0, usi=0;
            glGetIntegerv(GL_UNPACK_ALIGNMENT, &ua);
            glGetIntegerv(GL_UNPACK_ROW_LENGTH, &url);
            glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &usp);
            glGetIntegerv(GL_UNPACK_SKIP_ROWS, &usr);
            glGetIntegerv(GL_UNPACK_IMAGE_HEIGHT, &uih);
            glGetIntegerv(GL_UNPACK_SKIP_IMAGES, &usi);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
            glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
            glPixelStorei(GL_UNPACK_SKIP_IMAGES, 0);
            glTexSubImage3D(hdr.target, hdr.level, hdr.xoff, hdr.yoff, hdr.zoff,
                            hdr.width, hdr.height, hdr.depth, hdr.format, hdr.type,
                            payload + sizeof(hdr));
            glPixelStorei(GL_UNPACK_ALIGNMENT, ua);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, url);
            glPixelStorei(GL_UNPACK_SKIP_PIXELS, usp);
            glPixelStorei(GL_UNPACK_SKIP_ROWS, usr);
            glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, uih);
            glPixelStorei(GL_UNPACK_SKIP_IMAGES, usi);
        }
        break;
    }

    case LAR_OP_GL_COMPRESSED_TEX_IMAGE_2D: {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; uint32_t internalformat; int32_t width; int32_t height;
            int32_t border; int32_t imageSize; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        const void *ptr = hdr.is_pbo ? (const void *)(uintptr_t)hdr.pbo_off
                        : (hdr.has_data ? (const void *)(payload + sizeof(hdr)) : NULL);
        glCompressedTexImage2D(hdr.target, hdr.level, hdr.internalformat, hdr.width, hdr.height,
                               hdr.border, hdr.imageSize, ptr);
        break;
    }

    case LAR_OP_GL_COMPRESSED_TEX_SUB_IMAGE_2D: {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t width; int32_t height;
            uint32_t format; int32_t imageSize; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        const void *ptr = hdr.is_pbo ? (const void *)(uintptr_t)hdr.pbo_off
                        : (hdr.has_data ? (const void *)(payload + sizeof(hdr)) : NULL);
        glCompressedTexSubImage2D(hdr.target, hdr.level, hdr.xoff, hdr.yoff, hdr.width, hdr.height,
                                  hdr.format, hdr.imageSize, ptr);
        break;
    }

    case LAR_OP_GL_COMPRESSED_TEX_IMAGE_3D: {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; uint32_t internalformat; int32_t width; int32_t height;
            int32_t depth; int32_t border; int32_t imageSize; uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        const void *ptr = hdr.is_pbo ? (const void *)(uintptr_t)hdr.pbo_off
                        : (hdr.has_data ? (const void *)(payload + sizeof(hdr)) : NULL);
        glCompressedTexImage3D(hdr.target, hdr.level, hdr.internalformat, hdr.width, hdr.height,
                               hdr.depth, hdr.border, hdr.imageSize, ptr);
        break;
    }

    case LAR_OP_GL_COMPRESSED_TEX_SUB_IMAGE_3D: {
        struct __attribute__((packed)) {
            uint32_t target; int32_t level; int32_t xoff; int32_t yoff; int32_t zoff;
            int32_t width; int32_t height; int32_t depth; uint32_t format; int32_t imageSize;
            uint8_t has_data; uint8_t is_pbo; uint64_t pbo_off;
        } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        const void *ptr = hdr.is_pbo ? (const void *)(uintptr_t)hdr.pbo_off
                        : (hdr.has_data ? (const void *)(payload + sizeof(hdr)) : NULL);
        glCompressedTexSubImage3D(hdr.target, hdr.level, hdr.xoff, hdr.yoff, hdr.zoff,
                                  hdr.width, hdr.height, hdr.depth, hdr.format, hdr.imageSize, ptr);
        break;
    }

    case LAR_OP_GL_READ_PIXELS: {
        struct __attribute__((packed)) {
            int32_t x; int32_t y; int32_t w; int32_t h; uint32_t fmt; uint32_t ty; uint8_t is_pbo; uint64_t pbo_off;
        } req;
        if (plen < sizeof(req)) {
            if (flags & LAR_CMD_FLAG_SYNC) lar_reply_ok(shm, reply_fd, 0, 0);
            break;
        }
        memcpy(&req, payload, sizeof(req));
        if (req.is_pbo) {
            glReadPixels(req.x, req.y, req.w, req.h, req.fmt, req.ty, (void *)(uintptr_t)req.pbo_off);
            break;
        }
        uint32_t bpp = gl_bytes_per_pixel_srv(req.fmt, req.ty);
        uint64_t bytes = (uint64_t)req.w * (uint64_t)req.h * (uint64_t)bpp;
        if (bytes == 0 || bytes > LAR_GLES_REPLY_BUF_SIZE) {
            lar_reply_ok(shm, reply_fd, 0, 0);
            break;
        }
        GLint pa=4, prl=0, psp=0, psr=0;
        glGetIntegerv(GL_PACK_ALIGNMENT, &pa);
        glGetIntegerv(GL_PACK_ROW_LENGTH, &prl);
        glGetIntegerv(GL_PACK_SKIP_PIXELS, &psp);
        glGetIntegerv(GL_PACK_SKIP_ROWS, &psr);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glReadPixels(req.x, req.y, req.w, req.h, req.fmt, req.ty, shm->reply_data);
        glPixelStorei(GL_PACK_ALIGNMENT, pa);
        glPixelStorei(GL_PACK_ROW_LENGTH, prl);
        glPixelStorei(GL_PACK_SKIP_PIXELS, psp);
        glPixelStorei(GL_PACK_SKIP_ROWS, psr);
        lar_reply_ok(shm, reply_fd, bytes, (uint32_t)bytes);
        break;
    }

    case LAR_OP_GL_SHADER_SOURCE: {
        struct __attribute__((packed)) { uint32_t shader; uint32_t len; } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (sizeof(hdr) + hdr.len <= plen) {
            const GLchar *src = (const GLchar *)(payload + sizeof(hdr));
            GLint len = (GLint)hdr.len;
            glShaderSource(hdr.shader, 1, &src, &len);
        }
        break;
    }

    case LAR_OP_GL_GET_SHADER_INFO_LOG:
    case LAR_OP_GL_GET_PROGRAM_INFO_LOG:
    case LAR_OP_GL_GET_SHADER_SOURCE: {
        struct __attribute__((packed)) { uint32_t obj; int32_t bufSize; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsizei cap = req.bufSize;
        if (cap > (GLsizei)LAR_GLES_REPLY_BUF_SIZE - 1) cap = (GLsizei)LAR_GLES_REPLY_BUF_SIZE - 1;
        if (cap < 1) cap = 1;
        GLsizei out_len = 0;
        shm->reply_data[0] = 0;
        if (op == LAR_OP_GL_GET_SHADER_INFO_LOG) {
            glGetShaderInfoLog(req.obj, cap, &out_len, (GLchar *)shm->reply_data);
        } else if (op == LAR_OP_GL_GET_PROGRAM_INFO_LOG) {
            glGetProgramInfoLog(req.obj, cap, &out_len, (GLchar *)shm->reply_data);
        } else {
            glGetShaderSource(req.obj, cap, &out_len, (GLchar *)shm->reply_data);
        }
        lar_reply_ok(shm, reply_fd, (uint64_t)out_len, out_len > 0 ? (uint32_t)out_len : 0u);
        break;
    }

    case LAR_OP_GL_GET_ACTIVE_ATTRIB:
    case LAR_OP_GL_GET_ACTIVE_UNIFORM: {
        struct __attribute__((packed)) { uint32_t program; uint32_t index; int32_t bufSize; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsizei cap = req.bufSize > 4096 ? 4096 : (req.bufSize < 1 ? 1 : req.bufSize);
        GLsizei len = 0; GLint sz = 0; GLenum ty = 0;
        shm->reply_data[0] = 0;
        if (op == LAR_OP_GL_GET_ACTIVE_ATTRIB) {
            glGetActiveAttrib(req.program, req.index, cap, &len, &sz, &ty, (GLchar *)shm->reply_data);
        } else {
            glGetActiveUniform(req.program, req.index, cap, &len, &sz, &ty, (GLchar *)shm->reply_data);
        }
        shm->reply_u64_2 = (uint64_t)ty;
        shm->reply_u64_3 = (uint64_t)len;
        lar_reply_ok(shm, reply_fd, (uint64_t)(int64_t)sz, len > 0 ? (uint32_t)len : 0u);
        break;
    }

    case LAR_OP_GL_GET_ACTIVE_UNIFORM_BLOCK_NAME: {
        struct __attribute__((packed)) { uint32_t program; uint32_t index; int32_t bufSize; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsizei cap = req.bufSize > 4096 ? 4096 : (req.bufSize < 1 ? 1 : req.bufSize);
        GLsizei len = 0;
        shm->reply_data[0] = 0;
        glGetActiveUniformBlockName(req.program, req.index, cap, &len, (GLchar *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, (uint64_t)len, len > 0 ? (uint32_t)len : 0u);
        break;
    }

    case LAR_OP_GL_GET_ACTIVE_UNIFORM_BLOCKIV: {
        struct __attribute__((packed)) { uint32_t program; uint32_t index; uint32_t pname; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLint cnt = 1;
        if (req.pname == GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES) {
            glGetActiveUniformBlockiv(req.program, req.index, GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS, &cnt);
            if (cnt < 0 || cnt > 4096) cnt = 0;
        }
        if (cnt > 0) {
            glGetActiveUniformBlockiv(req.program, req.index, req.pname, (GLint *)shm->reply_data);
        }
        lar_reply_ok(shm, reply_fd, (uint64_t)cnt, (uint32_t)cnt * 4u);
        break;
    }

    case LAR_OP_GL_GET_UNIFORM_INDICES: {
        struct __attribute__((packed)) { uint32_t program; int32_t count; uint32_t total; } hdr;
        if (plen < sizeof(hdr)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.count <= 0 || hdr.count > 4096 || sizeof(hdr) + hdr.total > plen) {
            lar_reply_ok(shm, reply_fd, 0, 0);
            break;
        }
        const GLchar **ptrs = (const GLchar **)malloc((size_t)hdr.count * sizeof(GLchar *));
        const char *p = (const char *)(payload + sizeof(hdr));
        const char *end = p + hdr.total;
        for (int i = 0; i < hdr.count; i++) {
            ptrs[i] = (p < end) ? p : "";
            while (p < end && *p) p++;
            if (p < end) p++;
        }
        glGetUniformIndices(hdr.program, hdr.count, ptrs, (GLuint *)shm->reply_data);
        free(ptrs);
        lar_reply_ok(shm, reply_fd, (uint64_t)hdr.count, (uint32_t)hdr.count * 4u);
        break;
    }

    case LAR_OP_GL_GET_ACTIVE_UNIFORMSIV: {
        struct __attribute__((packed)) { uint32_t program; int32_t count; uint32_t pname; } hdr;
        if (plen < sizeof(hdr)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.count <= 0 || hdr.count > 4096 || sizeof(hdr) + (uint32_t)hdr.count * 4u > plen) {
            lar_reply_ok(shm, reply_fd, 0, 0);
            break;
        }
        glGetActiveUniformsiv(hdr.program, hdr.count, (const GLuint *)(payload + sizeof(hdr)),
                              hdr.pname, (GLint *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, (uint64_t)hdr.count, (uint32_t)hdr.count * 4u);
        break;
    }

    case LAR_OP_GL_GET_UNIFORM_FV:
    case LAR_OP_GL_GET_UNIFORM_IV:
    case LAR_OP_GL_GET_UNIFORM_UIV: {
        struct __attribute__((packed)) { uint32_t program; int32_t location; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        uint32_t comps = lookup_uniform_comps(req.program, req.location);
        if (op == LAR_OP_GL_GET_UNIFORM_FV) glGetUniformfv(req.program, req.location, (GLfloat *)shm->reply_data);
        else if (op == LAR_OP_GL_GET_UNIFORM_IV) glGetUniformiv(req.program, req.location, (GLint *)shm->reply_data);
        else glGetUniformuiv(req.program, req.location, (GLuint *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, comps, comps * 4u);
        break;
    }

    case LAR_OP_GL_TRANSFORM_FEEDBACK_VARYINGS: {
        struct __attribute__((packed)) { uint32_t program; int32_t count; uint32_t mode; uint32_t total; } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.count < 0 || hdr.count > 1024 || sizeof(hdr) + hdr.total > plen) break;
        const GLchar **ptrs = hdr.count ? (const GLchar **)malloc((size_t)hdr.count * sizeof(GLchar *)) : NULL;
        const char *p = (const char *)(payload + sizeof(hdr));
        const char *end = p + hdr.total;
        for (int i = 0; i < hdr.count; i++) {
            ptrs[i] = (p < end) ? p : "";
            while (p < end && *p) p++;
            if (p < end) p++;
        }
        glTransformFeedbackVaryings(hdr.program, hdr.count, ptrs, hdr.mode);
        free(ptrs);
        break;
    }

    case LAR_OP_GL_GET_TRANSFORM_FEEDBACK_VARYING: {
        struct __attribute__((packed)) { uint32_t program; uint32_t index; int32_t bufSize; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsizei cap = req.bufSize > 4096 ? 4096 : (req.bufSize < 1 ? 1 : req.bufSize);
        GLsizei len = 0, sz = 0; GLenum ty = 0;
        shm->reply_data[0] = 0;
        glGetTransformFeedbackVarying(req.program, req.index, cap, &len, &sz, &ty, (GLchar *)shm->reply_data);
        shm->reply_u64_2 = (uint64_t)ty;
        shm->reply_u64_3 = (uint64_t)len;
        lar_reply_ok(shm, reply_fd, (uint64_t)sz, len > 0 ? (uint32_t)len : 0u);
        break;
    }

    case LAR_OP_GL_GET_PROGRAM_BINARY: {
        struct __attribute__((packed)) { uint32_t program; int32_t bufSize; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsizei cap = req.bufSize;
        if (cap > (GLsizei)LAR_GLES_REPLY_BUF_SIZE) cap = (GLsizei)LAR_GLES_REPLY_BUF_SIZE;
        if (cap < 0) cap = 0;
        GLsizei out_len = 0;
        GLenum fmt = 0;
        if (cap > 0) glGetProgramBinary(req.program, cap, &out_len, &fmt, shm->reply_data);
        lar_reply_ok(shm, reply_fd, (uint64_t)fmt, out_len > 0 ? (uint32_t)out_len : 0u);
        break;
    }

    case LAR_OP_GL_PROGRAM_BINARY: {
        struct __attribute__((packed)) { uint32_t program; uint32_t fmt; int32_t len; } hdr;
        if (plen < sizeof(hdr)) break;
        memcpy(&hdr, payload, sizeof(hdr));
        if (hdr.len > 0 && sizeof(hdr) + (uint32_t)hdr.len <= plen) {
            glProgramBinary(hdr.program, hdr.fmt, payload + sizeof(hdr), hdr.len);
        }
        break;
    }

    case LAR_OP_GL_GET_SHADER_PRECISION_FORMAT: {
        struct __attribute__((packed)) { uint32_t st; uint32_t pt; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLint out[3] = { 0, 0, 0 };
        glGetShaderPrecisionFormat(req.st, req.pt, out, &out[2]);
        memcpy(shm->reply_data, out, 12u);
        lar_reply_ok(shm, reply_fd, 0, 12u);
        break;
    }

    case LAR_OP_GL_GET_ATTACHED_SHADERS: {
        struct __attribute__((packed)) { uint32_t program; int32_t maxCount; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsizei mc = req.maxCount > 256 ? 256 : (req.maxCount < 0 ? 0 : req.maxCount);
        GLsizei cnt = 0;
        if (mc > 0) glGetAttachedShaders(req.program, mc, &cnt, (GLuint *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, (uint64_t)cnt, cnt > 0 ? (uint32_t)cnt * 4u : 0u);
        break;
    }

    /* ---------- Framebuffer 0 Virtualization ---------- */

    case LAR_OP_GL_BIND_FRAMEBUFFER: {
        struct __attribute__((packed)) { uint32_t target; uint32_t fbo; } a;
        if (plen < sizeof(a)) break;
        memcpy(&a, payload, sizeof(a));
        bool use_virt = (w->cur_ctx && w->cur_draw && !w->cur_draw->is_pbuffer && w->cur_ctx->default_fbo != 0);
        if (w->cur_ctx) {
            if (a.target == GL_FRAMEBUFFER || a.target == GL_DRAW_FRAMEBUFFER) w->cur_ctx->guest_draw_fbo = a.fbo;
            if (a.target == GL_FRAMEBUFFER || a.target == GL_READ_FRAMEBUFFER) w->cur_ctx->guest_read_fbo = a.fbo;
        }
        GLuint real_fbo = (a.fbo == 0 && use_virt) ? w->cur_ctx->default_fbo : a.fbo;
        glBindFramebuffer(a.target, real_fbo);
        break;
    }

    case LAR_OP_GL_DELETE_FRAMEBUFFERS: {
        int32_t n = 0;
        if (plen >= 4) {
            memcpy(&n, payload, 4);
            if (n > 0 && 4u + (uint32_t)n * 4u <= plen) {
                const GLuint *ids = (const GLuint *)(payload + 4);
                glDeleteFramebuffers((GLsizei)n, ids);
                bool use_virt = (w->cur_ctx && w->cur_draw && !w->cur_draw->is_pbuffer && w->cur_ctx->default_fbo != 0);
                if (w->cur_ctx) {
                    bool rebind_draw = false, rebind_read = false;
                    for (int32_t i = 0; i < n; i++) {
                        if (ids[i] != 0 && w->cur_ctx->guest_draw_fbo == ids[i]) {
                            w->cur_ctx->guest_draw_fbo = 0;
                            rebind_draw = true;
                        }
                        if (ids[i] != 0 && w->cur_ctx->guest_read_fbo == ids[i]) {
                            w->cur_ctx->guest_read_fbo = 0;
                            rebind_read = true;
                        }
                    }
                    if (use_virt) {
                        if (rebind_draw) glBindFramebuffer(GL_DRAW_FRAMEBUFFER, w->cur_ctx->default_fbo);
                        if (rebind_read) glBindFramebuffer(GL_READ_FRAMEBUFFER, w->cur_ctx->default_fbo);
                    }
                }
            }
        }
        break;
    }

    case LAR_OP_GL_DRAW_BUFFERS: {
        int32_t n = 0;
        if (plen < 4) break;
        memcpy(&n, payload, 4);
        if (n <= 0 || n > 16 || 4u + (uint32_t)n * 4u > plen) break;
        GLenum bufs[16];
        memcpy(bufs, payload + 4, (size_t)n * 4u);
        bool on_virt = (w->cur_ctx && w->cur_draw && !w->cur_draw->is_pbuffer && w->cur_ctx->guest_draw_fbo == 0);
        if (on_virt) {
            for (int i = 0; i < n; i++) {
                if (bufs[i] == GL_BACK) bufs[i] = GL_COLOR_ATTACHMENT0;
            }
        }
        glDrawBuffers(n, bufs);
        break;
    }

    case LAR_OP_GL_READ_BUFFER: {
        uint32_t src = GL_BACK;
        if (plen >= 4) memcpy(&src, payload, 4);
        bool on_virt = (w->cur_ctx && w->cur_read && !w->cur_read->is_pbuffer && w->cur_ctx->guest_read_fbo == 0);
        if (on_virt && src == GL_BACK) src = GL_COLOR_ATTACHMENT0;
        glReadBuffer(src);
        break;
    }

    case LAR_OP_GL_INVALIDATE_FRAMEBUFFER:
    case LAR_OP_GL_INVALIDATE_SUB_FRAMEBUFFER: {
        struct __attribute__((packed)) { uint32_t target; int32_t count; int32_t x; int32_t y; int32_t w; int32_t h; } hdr;
        size_t hsz = (op == LAR_OP_GL_INVALIDATE_FRAMEBUFFER) ? 8u : sizeof(hdr);
        if (plen < hsz) break;
        memset(&hdr, 0, sizeof(hdr));
        memcpy(&hdr, payload, hsz);
        if (hdr.count <= 0 || hdr.count > 16 || hsz + (uint32_t)hdr.count * 4u > plen) break;
        GLenum atts[16];
        memcpy(atts, payload + hsz, (size_t)hdr.count * 4u);
        bool on_virt = (w->cur_ctx && w->cur_draw && !w->cur_draw->is_pbuffer &&
                        ((hdr.target == GL_READ_FRAMEBUFFER) ? (w->cur_ctx->guest_read_fbo == 0)
                                                             : (w->cur_ctx->guest_draw_fbo == 0)));
        if (on_virt) {
            for (int i = 0; i < hdr.count; i++) {
                if (atts[i] == GL_COLOR) atts[i] = GL_COLOR_ATTACHMENT0;
                else if (atts[i] == GL_DEPTH) atts[i] = GL_DEPTH_ATTACHMENT;
                else if (atts[i] == GL_STENCIL) atts[i] = GL_STENCIL_ATTACHMENT;
            }
        }
        if (op == LAR_OP_GL_INVALIDATE_FRAMEBUFFER) {
            glInvalidateFramebuffer(hdr.target, hdr.count, atts);
        } else {
            glInvalidateSubFramebuffer(hdr.target, hdr.count, atts, hdr.x, hdr.y, hdr.w, hdr.h);
        }
        break;
    }

    /* ---------- Strings & State Getters ---------- */

    case LAR_OP_GL_GET_STRING: {
        uint32_t name = 0;
        if (plen >= 4) memcpy(&name, payload, 4);
        if (name == GL_EXTENSIONS) {
            build_filtered_extensions((char *)shm->reply_data, LAR_GLES_REPLY_BUF_SIZE, NULL, 0);
            size_t l = strlen((const char *)shm->reply_data);
            lar_reply_ok(shm, reply_fd, l, (uint32_t)l);
            break;
        }
        const char *s = (const char *)glGetString(name);
        if (!s) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        size_t l = strlen(s);
        if (l >= LAR_GLES_REPLY_BUF_SIZE) l = LAR_GLES_REPLY_BUF_SIZE - 1;
        memcpy(shm->reply_data, s, l);
        lar_reply_ok(shm, reply_fd, l, (uint32_t)l);
        break;
    }

    case LAR_OP_GL_GET_STRINGI: {
        struct __attribute__((packed)) { uint32_t name; uint32_t index; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        if (req.name == GL_EXTENSIONS) {
            const char *list[512];
            uint32_t cnt = build_filtered_extensions(NULL, 0, list, 512);
            if (req.index >= cnt || !list[req.index]) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
            size_t l = strlen(list[req.index]);
            memcpy(shm->reply_data, list[req.index], l);
            lar_reply_ok(shm, reply_fd, l, (uint32_t)l);
            break;
        }
        const char *s = (const char *)glGetStringi(req.name, req.index);
        if (!s) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        size_t l = strlen(s);
        if (l >= LAR_GLES_REPLY_BUF_SIZE) l = LAR_GLES_REPLY_BUF_SIZE - 1;
        memcpy(shm->reply_data, s, l);
        lar_reply_ok(shm, reply_fd, l, (uint32_t)l);
        break;
    }

    case LAR_OP_GL_GET_INTEGERV: {
        uint32_t pname = 0;
        if (plen < 4) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&pname, payload, 4);
        if (pname == GL_NUM_EXTENSIONS) {
            GLint v = (GLint)build_filtered_extensions(NULL, 0, NULL, 0);
            memcpy(shm->reply_data, &v, 4u);
            lar_reply_ok(shm, reply_fd, 1, 4u);
            break;
        }
        if (w->cur_ctx && (pname == GL_FRAMEBUFFER_BINDING || pname == GL_DRAW_FRAMEBUFFER_BINDING)) {
            GLint v = (GLint)w->cur_ctx->guest_draw_fbo;
            memcpy(shm->reply_data, &v, 4u);
            lar_reply_ok(shm, reply_fd, 1, 4u);
            break;
        }
        if (w->cur_ctx && pname == GL_READ_FRAMEBUFFER_BINDING) {
            GLint v = (GLint)w->cur_ctx->guest_read_fbo;
            memcpy(shm->reply_data, &v, 4u);
            lar_reply_ok(shm, reply_fd, 1, 4u);
            break;
        }
        uint32_t n = gl_get_pname_count(pname);
        if (n > 0) glGetIntegerv(pname, (GLint *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, n, n * 4u);
        break;
    }

    case LAR_OP_GL_GET_INTEGER64V: {
        uint32_t pname = 0;
        if (plen < 4) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&pname, payload, 4);
        uint32_t n = gl_get_pname_count(pname);
        if (n > 0) glGetInteger64v(pname, (GLint64 *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, n, n * 8u);
        break;
    }

    case LAR_OP_GL_GET_FLOATV: {
        uint32_t pname = 0;
        if (plen < 4) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&pname, payload, 4);
        uint32_t n = gl_get_pname_count(pname);
        if (n > 0) glGetFloatv(pname, (GLfloat *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, n, n * 4u);
        break;
    }

    case LAR_OP_GL_GET_BOOLEANV: {
        uint32_t pname = 0;
        if (plen < 4) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&pname, payload, 4);
        uint32_t n = gl_get_pname_count(pname);
        if (n > 0) glGetBooleanv(pname, (GLboolean *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, n, n);
        break;
    }

    case LAR_OP_GL_GET_INTEGERI_V: {
        struct __attribute__((packed)) { uint32_t target; uint32_t index; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLint v = 0; glGetIntegeri_v(req.target, req.index, &v);
        memcpy(shm->reply_data, &v, 4u);
        lar_reply_ok(shm, reply_fd, 1, 4u);
        break;
    }

    case LAR_OP_GL_GET_INTEGER64I_V: {
        struct __attribute__((packed)) { uint32_t target; uint32_t index; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLint64 v = 0; glGetInteger64i_v(req.target, req.index, &v);
        memcpy(shm->reply_data, &v, 8u);
        lar_reply_ok(shm, reply_fd, 1, 8u);
        break;
    }

    case LAR_OP_GL_GET_BOOLEANI_V: {
        struct __attribute__((packed)) { uint32_t target; uint32_t index; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLboolean v = 0; glGetBooleani_v(req.target, req.index, &v);
        shm->reply_data[0] = v;
        lar_reply_ok(shm, reply_fd, 1, 1u);
        break;
    }

    case LAR_OP_GL_GET_BUFFER_PARAMETERIV: {
        struct __attribute__((packed)) { uint32_t target; uint32_t pname; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLint v = 0; glGetBufferParameteriv(req.target, req.pname, &v);
        memcpy(shm->reply_data, &v, 4u);
        lar_reply_ok(shm, reply_fd, 1, 4u);
        break;
    }

    case LAR_OP_GL_GET_BUFFER_PARAMETERI64V: {
        struct __attribute__((packed)) { uint32_t target; uint32_t pname; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLint64 v = 0; glGetBufferParameteri64v(req.target, req.pname, &v);
        memcpy(shm->reply_data, &v, 8u);
        lar_reply_ok(shm, reply_fd, 1, 8u);
        break;
    }

    case LAR_OP_GL_GET_INTERNALFORMATIV: {
        struct __attribute__((packed)) { uint32_t target; uint32_t fmt; uint32_t pname; int32_t count; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsizei cnt = req.count > 256 ? 256 : (req.count < 0 ? 0 : req.count);
        if (cnt > 0) glGetInternalformativ(req.target, req.fmt, req.pname, cnt, (GLint *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, (uint64_t)cnt, (uint32_t)cnt * 4u);
        break;
    }

    case LAR_OP_GL_GET_VERTEX_ATTRIB_FV:
    case LAR_OP_GL_GET_VERTEX_ATTRIB_IV:
    case LAR_OP_GL_GET_VERTEX_ATTRIB_IIV:
    case LAR_OP_GL_GET_VERTEX_ATTRIB_IUIV: {
        struct __attribute__((packed)) { uint32_t index; uint32_t pname; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        uint32_t n = (req.pname == GL_CURRENT_VERTEX_ATTRIB) ? 4u : 1u;
        if (op == LAR_OP_GL_GET_VERTEX_ATTRIB_FV) glGetVertexAttribfv(req.index, req.pname, (GLfloat *)shm->reply_data);
        else if (op == LAR_OP_GL_GET_VERTEX_ATTRIB_IV) glGetVertexAttribiv(req.index, req.pname, (GLint *)shm->reply_data);
        else if (op == LAR_OP_GL_GET_VERTEX_ATTRIB_IIV) glGetVertexAttribIiv(req.index, req.pname, (GLint *)shm->reply_data);
        else glGetVertexAttribIuiv(req.index, req.pname, (GLuint *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, n, n * 4u);
        break;
    }

    /* ---------- GLES 3.0 Sync Objects ---------- */

    case LAR_OP_GL_FENCE_SYNC: {
        struct __attribute__((packed)) { uint32_t cond; uint32_t flags; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsync s = glFenceSync(req.cond, req.flags);
        uint64_t id = s ? store_gsync(s) : 0;
        lar_reply_ok(shm, reply_fd, id, 0);
        break;
    }
    case LAR_OP_GL_DELETE_SYNC: {
        uint64_t id = 0;
        if (plen >= 8) memcpy(&id, payload, 8);
        GLsync s = remove_gsync(id);
        if (s) glDeleteSync(s);
        break;
    }
    case LAR_OP_GL_CLIENT_WAIT_SYNC: {
        struct __attribute__((packed)) { uint64_t id; uint32_t flags; uint64_t timeout; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, GL_ALREADY_SIGNALED, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsync s = lookup_gsync(req.id);
        GLenum r = s ? glClientWaitSync(s, req.flags, req.timeout) : GL_ALREADY_SIGNALED;
        lar_reply_ok(shm, reply_fd, (uint64_t)r, 0);
        break;
    }
    case LAR_OP_GL_WAIT_SYNC: {
        struct __attribute__((packed)) { uint64_t id; uint32_t flags; uint64_t timeout; } req;
        if (plen < sizeof(req)) break;
        memcpy(&req, payload, sizeof(req));
        GLsync s = lookup_gsync(req.id);
        if (s) glWaitSync(s, req.flags, req.timeout);
        break;
    }
    case LAR_OP_GL_IS_SYNC: {
        uint64_t id = 0;
        if (plen >= 8) memcpy(&id, payload, 8);
        GLsync s = lookup_gsync(id);
        lar_reply_ok(shm, reply_fd, s ? (uint64_t)glIsSync(s) : 0ULL, 0);
        break;
    }
    case LAR_OP_GL_GET_SYNCIV: {
        struct __attribute__((packed)) { uint64_t id; uint32_t pname; int32_t count; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLsync s = lookup_gsync(req.id);
        GLsizei len = 0;
        GLsizei cnt = req.count > 16 ? 16 : (req.count < 0 ? 0 : req.count);
        if (s && cnt > 0) glGetSynciv(s, req.pname, cnt, &len, (GLint *)shm->reply_data);
        lar_reply_ok(shm, reply_fd, (uint64_t)len, len > 0 ? (uint32_t)len * 4u : 0u);
        break;
    }

    /* ---------- GL_OES_EGL_image ---------- */

    case LAR_OP_GL_EGL_IMAGE_TARGET_TEX2D: {
        struct __attribute__((packed)) { uint32_t target; uint64_t img_id; } a;
        if (plen < sizeof(a) || !g_glEGLImageTargetTexture2DOES) break;
        memcpy(&a, payload, sizeof(a));
        EGLImageKHR img = lookup_egl_image(a.img_id);
        if (img != EGL_NO_IMAGE_KHR) {
            g_glEGLImageTargetTexture2DOES(a.target, (GLeglImageOES)img);
        }
        break;
    }
    case LAR_OP_GL_EGL_IMAGE_TARGET_RBO: {
        struct __attribute__((packed)) { uint32_t target; uint64_t img_id; } a;
        if (plen < sizeof(a) || !g_glEGLImageTargetRBO) break;
        memcpy(&a, payload, sizeof(a));
        EGLImageKHR img = lookup_egl_image(a.img_id);
        if (img != EGL_NO_IMAGE_KHR) {
            g_glEGLImageTargetRBO(a.target, (GLeglImageOES)img);
        }
        break;
    }

    case LAR_OP_GL_GET_QUERY_OBJECT_UI64V: {
        struct __attribute__((packed)) { uint32_t id; uint32_t pname; } req;
        if (plen < sizeof(req)) { lar_reply_ok(shm, reply_fd, 0, 0); break; }
        memcpy(&req, payload, sizeof(req));
        GLuint64 v = 0;
        if (g_glGetQueryObjectui64vEXT) g_glGetQueryObjectui64vEXT(req.id, req.pname, &v);
        lar_reply_ok(shm, reply_fd, v, 0);
        break;
    }
    case LAR_OP_GL_QUERY_COUNTER: {
        struct __attribute__((packed)) { uint32_t id; uint32_t target; } req;
        if (plen >= sizeof(req) && g_glQueryCounterEXT) {
            memcpy(&req, payload, sizeof(req));
            g_glQueryCounterEXT(req.id, req.target);
        }
        break;
    }

    /* ========== Auto-Generated GLES 3.2 Opcodes (200+) ========== */
#include "gen/gles_server_gen.c"

    default:
        LOGW("Unknown opcode %u (plen=%u)", op, plen);
        if (flags & LAR_CMD_FLAG_SYNC) {
            lar_reply_finish(shm, reply_fd, -1, 0, 0);
        }
        break;
    }
}

static void *worker_main(void *arg) {
    worker_t *w = (worker_t *)arg;
    lar_gles_shm_t *shm = w->shm;
    uint64_t rp = atomic_load_explicit(&shm->read_pos, memory_order_relaxed);
    int idle_spins = 0;

    for (;;) {
        uint64_t wp = atomic_load_explicit(&shm->write_pos, memory_order_acquire);
        if (rp == wp) {
            if (atomic_load_explicit(&shm->client_closed, memory_order_acquire)) break;
            if (idle_spins < 4000) {
                idle_spins++;
#if defined(__aarch64__)
                __asm__ volatile("yield");
#endif
                continue;
            }
            atomic_store_explicit(&shm->server_sleeping, 1u, memory_order_release);
            /* Re-check after publishing server_sleeping=1 to avoid missed wakeup */
            if (atomic_load_explicit(&shm->write_pos, memory_order_acquire) != rp ||
                atomic_load_explicit(&shm->client_closed, memory_order_acquire)) {
                atomic_store_explicit(&shm->server_sleeping, 0u, memory_order_relaxed);
                idle_spins = 0;
                continue;
            }
            struct pollfd pfds[2] = {
                { .fd = w->kick_fd, .events = POLLIN },
                { .fd = w->sock_fd, .events = POLLHUP | POLLERR },
            };
            int pr = poll(pfds, 2, 250);
            atomic_store_explicit(&shm->server_sleeping, 0u, memory_order_relaxed);
            idle_spins = 0;
            if (pr > 0 && (pfds[0].revents & POLLIN)) {
                uint64_t val = 0;
                ssize_t ignored = read(w->kick_fd, &val, sizeof(val));
                (void)ignored;
            }
            if (pr > 0 && (pfds[1].revents & (POLLHUP | POLLERR))) {
                /* Drain any remaining commands before exiting */
                if (atomic_load_explicit(&shm->write_pos, memory_order_acquire) == rp) break;
            }
            continue;
        }

        idle_spins = 0;
        while (rp != wp) {
            uint32_t off = (uint32_t)(rp & LAR_GLES_RING_MASK);
            uint32_t tail = LAR_GLES_RING_DATA_SIZE - off;
            if (tail < sizeof(lar_cmd_hdr_t)) {
                rp += tail;
                continue;
            }
            lar_cmd_hdr_t hdr;
            memcpy(&hdr, shm->ring_data + off, sizeof(hdr));
            if (hdr.op == LAR_OP_WRAP) {
                rp += tail;
                atomic_store_explicit(&shm->read_pos, rp, memory_order_release);
                continue;
            }
            uint32_t total = (uint32_t)sizeof(lar_cmd_hdr_t) + hdr.payload_len;
            uint32_t aligned = lar_align8(total);
            if (off + total > LAR_GLES_RING_DATA_SIZE) {
                LOGE("Corrupt packet off=%u total=%u op=%u", off, total, hdr.op);
                rp = wp;
                break;
            }
            dispatch_cmd(w, hdr.op, hdr.flags, shm->ring_data + off + sizeof(hdr), hdr.payload_len);
            rp += aligned;
            atomic_store_explicit(&shm->read_pos, rp, memory_order_release);
            wp = atomic_load_explicit(&shm->write_pos, memory_order_acquire);
        }
    }

    if (g_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglReleaseThread();
    }
    munmap(w->shm, sizeof(lar_gles_shm_t));
    close(w->mem_fd);
    close(w->kick_fd);
    close(w->reply_fd);
    close(w->sock_fd);
    free(w);
    return NULL;
}

static bool accept_client_handshake(int cfd) {
    lar_gles_hello_t hello;
    memset(&hello, 0, sizeof(hello));
    struct iovec iov = { .iov_base = &hello, .iov_len = sizeof(hello) };
    union {
        char buf[CMSG_SPACE(sizeof(int) * 3)];
        struct cmsghdr align;
    } u;
    memset(&u, 0, sizeof(u));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = u.buf;
    mh.msg_controllen = sizeof(u.buf);

    ssize_t n;
    do {
        n = recvmsg(cfd, &mh, MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);
    if (n != (ssize_t)sizeof(hello) || hello.magic != LAR_GLES_SHM_MAGIC) {
        return false;
    }

    int fds[3] = { -1, -1, -1 };
    int fd_cnt = 0;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int cnt = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            int *src = (int *)CMSG_DATA(cm);
            for (int i = 0; i < cnt && fd_cnt < 3; i++) {
                fds[fd_cnt++] = src[i];
            }
        }
    }
    if (fd_cnt != 3 || fds[0] < 0 || fds[1] < 0 || fds[2] < 0) {
        for (int i = 0; i < 3; i++) if (fds[i] >= 0) close(fds[i]);
        return false;
    }

    lar_gles_shm_t *shm = (lar_gles_shm_t *)mmap(
        NULL, sizeof(lar_gles_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
    if (shm == MAP_FAILED) {
        for (int i = 0; i < 3; i++) close(fds[i]);
        return false;
    }

    worker_t *w = (worker_t *)calloc(1, sizeof(*w));
    if (!w) {
        munmap(shm, sizeof(lar_gles_shm_t));
        for (int i = 0; i < 3; i++) close(fds[i]);
        return false;
    }
    w->sock_fd = cfd;
    w->mem_fd = fds[0];
    w->kick_fd = fds[1];
    w->reply_fd = fds[2];
    w->shm = shm;
    w->client_pid = hello.pid;
    w->client_tid = hello.tid;

    uint8_t ack = 1;
    if (!send_all(cfd, &ack, 1)) {
        munmap(shm, sizeof(lar_gles_shm_t));
        for (int i = 0; i < 3; i++) close(fds[i]);
        free(w);
        return false;
    }

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, worker_main, w) != 0) {
        pthread_attr_destroy(&attr);
        munmap(shm, sizeof(lar_gles_shm_t));
        for (int i = 0; i < 3; i++) close(fds[i]);
        free(w);
        return false;
    }
    pthread_attr_destroy(&attr);
    return true;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    const char *sock_path = getenv("LAR_GLES_SOCK");
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--socket-path") == 0) {
            sock_path = argv[i + 1];
        }
    }
    if (!sock_path || !sock_path[0]) {
        sock_path = "/tmp/lar-gles.sock";
    }

    if (!init_android_egl()) {
        LOGE("Fatal: failed to initialize Android EGL");
        return 1;
    }

    unlink(sock_path);
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0) {
        LOGE("socket() failed: %s", strerror(errno));
        return 1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        LOGE("socket path too long: %s", sock_path);
        return 1;
    }
    strcpy(addr.sun_path, sock_path);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        LOGE("bind(%s) failed: %s", sock_path, strerror(errno));
        return 1;
    }
    chmod(sock_path, 0666);
    if (listen(lfd, 64) != 0) {
        LOGE("listen() failed: %s", strerror(errno));
        return 1;
    }
    LOGI("Listening on %s (LAR_AHB_SOCK=%s)", sock_path, getenv("LAR_AHB_SOCK") ? getenv("LAR_AHB_SOCK") : "(unset)");

    for (;;) {
        int cfd = accept4(lfd, NULL, NULL, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            LOGE("accept4 failed: %s", strerror(errno));
            break;
        }
        if (!accept_client_handshake(cfd)) {
            close(cfd);
        }
    }
    close(lfd);
    return 0;
}
