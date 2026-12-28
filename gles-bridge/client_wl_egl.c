#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Standard Wayland 1.x wl_egl_window ABI */
struct wl_surface;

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

#define WL_EGL_WINDOW_VERSION 3

__attribute__((visibility("default")))
struct wl_egl_window *wl_egl_window_create(struct wl_surface *surface, int width, int height) {
    if (width <= 0 || height <= 0) {
        width = width > 0 ? width : 1;
        height = height > 0 ? height : 1;
    }
    struct wl_egl_window *win = (struct wl_egl_window *)calloc(1, sizeof(*win));
    if (!win) return NULL;
    *(intptr_t *)&win->version = WL_EGL_WINDOW_VERSION;
    win->surface = surface;
    win->width = width;
    win->height = height;
    return win;
}

__attribute__((visibility("default")))
void wl_egl_window_destroy(struct wl_egl_window *win) {
    if (!win) return;
    if (win->destroy_window_callback) {
        win->destroy_window_callback(win);
    }
    free(win);
}

__attribute__((visibility("default")))
void wl_egl_window_resize(struct wl_egl_window *win, int width, int height, int dx, int dy) {
    if (!win) return;
    if (width <= 0) width = 1;
    if (height <= 0) height = 1;
    win->width = width;
    win->height = height;
    win->dx = dx;
    win->dy = dy;
    if (win->resize_callback) {
        win->resize_callback(win, win->driver_private);
    }
}

__attribute__((visibility("default")))
void wl_egl_window_get_attached_size(struct wl_egl_window *win, int *width, int *height) {
    if (!win) return;
    if (width) *width = win->attached_width;
    if (height) *height = win->attached_height;
}
