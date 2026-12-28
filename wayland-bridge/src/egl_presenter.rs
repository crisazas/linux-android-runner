#[cfg(target_os = "android")]
use std::ffi::{c_char, c_int, c_uint, CStr};
use std::ffi::c_void;
use std::os::fd::RawFd;

use crate::ahb::AhbBuffer;
use crate::android_window::ShmPixelFormat;
use std::sync::Arc;

// DRM fourcc format constants (little-endian)
pub const DRM_FORMAT_XRGB8888: u32 = 0x3432_5258; // 'XR24'
pub const DRM_FORMAT_ARGB8888: u32 = 0x3432_5241; // 'AR24'
pub const DRM_FORMAT_XBGR8888: u32 = 0x3432_4258; // 'XB24'
pub const DRM_FORMAT_ABGR8888: u32 = 0x3432_4241; // 'AB24'
pub const DRM_FORMAT_MOD_LINEAR: u64 = 0;
pub const DRM_FORMAT_MOD_INVALID: u64 = 0x00ff_ffff_ffff_ffff;

#[derive(Debug, Clone, Copy)]
pub struct DamageRect {
    pub x: i32,
    pub y: i32,
    pub width: i32,
    pub height: i32,
}

impl DamageRect {
    pub fn union(self, other: Self) -> Self {
        let x1 = self.x.min(other.x);
        let y1 = self.y.min(other.y);
        let x2 = (self.x.saturating_add(self.width)).max(other.x.saturating_add(other.width));
        let y2 = (self.y.saturating_add(self.height)).max(other.y.saturating_add(other.height));
        Self {
            x: x1,
            y: y1,
            width: (x2 - x1).max(0),
            height: (y2 - y1).max(0),
        }
    }

    pub fn clamp(self, max_w: i32, max_h: i32) -> Option<Self> {
        let x1 = self.x.clamp(0, max_w);
        let y1 = self.y.clamp(0, max_h);
        let x2 = self.x.saturating_add(self.width).clamp(0, max_w);
        let y2 = self.y.saturating_add(self.height).clamp(0, max_h);
        if x2 <= x1 || y2 <= y1 {
            None
        } else {
            Some(Self {
                x: x1,
                y: y1,
                width: x2 - x1,
                height: y2 - y1,
            })
        }
    }
}

pub struct DmabufPresentInfo {
    pub buffer_key: u64,
    pub fd: RawFd,
    pub width: i32,
    pub height: i32,
    pub offset: u32,
    pub stride: u32,
    pub drm_format: u32,
    pub modifier: u64,
    pub ahb: Option<Arc<AhbBuffer>>,
}

pub enum OverlaySource<'a> {
    Shm {
        pixels: &'a [u8],
        stride: i32,
        format: ShmPixelFormat,
        damage: Option<DamageRect>,
        flip_y: bool,
    },
    Dmabuf(DmabufPresentInfo),
    Ahb {
        ahb: Arc<AhbBuffer>,
        token_id: u64,
        flip_y: bool,
        opaque: bool,
    },
}

pub struct PopupOverlay<'a> {
    pub surface_key: u64,
    pub x: i32,
    pub y: i32,
    pub width: i32,
    pub height: i32,
    pub source: OverlaySource<'a>,
}

/// Computes an aspect-ratio-preserving destination rectangle `(x, y_top, w, h)` inside a
/// `(surf_w, surf_h)` Android SurfaceView for a Linux client buffer of size `(buf_w, buf_h)`.
///
/// - When `buf_w == surf_w && buf_h == surf_h` (maximized apps like Firefox, foot, GTK4),
///   this returns the exact full surface `(0, 0, surf_w, surf_h)` with zero borders.
/// - When the Linux client chooses a different aspect ratio (e.g. `mpv` pseudo-gui 4:3/16:9,
///   fixed-size dialogs, or mid-resize frames when the soft keyboard opens), it fits uniformly
///   and centers cleanly with black letterbox bars — never stretching or deforming the image.
pub fn compute_fit_rect(surf_w: i32, surf_h: i32, buf_w: i32, buf_h: i32) -> (i32, i32, i32, i32) {
    if surf_w <= 0 || surf_h <= 0 {
        return (0, 0, buf_w.max(1), buf_h.max(1));
    }
    if buf_w <= 0 || buf_h <= 0 || (buf_w == surf_w && buf_h == surf_h) {
        return (0, 0, surf_w, surf_h);
    }
    let scale_x = surf_w as f64 / buf_w as f64;
    let scale_y = surf_h as f64 / buf_h as f64;
    let scale = scale_x.min(scale_y);
    let dst_w = ((buf_w as f64 * scale).round() as i32).clamp(1, surf_w);
    let dst_h = ((buf_h as f64 * scale).round() as i32).clamp(1, surf_h);
    let dst_x = (surf_w - dst_w) / 2;
    let dst_y_top = (surf_h - dst_h) / 2;
    (dst_x, dst_y_top, dst_w, dst_h)
}

#[cfg(target_os = "android")]
mod imp {
    use super::*;

    type EGLDisplay = *mut c_void;
    type EGLConfig = *mut c_void;
    type EGLContext = *mut c_void;
    type EGLSurface = *mut c_void;
    type EGLImageKHR = *mut c_void;
    type EGLSyncKHR = *mut c_void;
    type EGLClientBuffer = *mut c_void;
    type EGLint = i32;
    type EGLenum = u32;
    type EGLBoolean = u32;

    const EGL_DEFAULT_DISPLAY: *mut c_void = std::ptr::null_mut();
    const EGL_NO_DISPLAY: EGLDisplay = std::ptr::null_mut();
    const EGL_NO_CONTEXT: EGLContext = std::ptr::null_mut();
    const EGL_NO_SURFACE: EGLSurface = std::ptr::null_mut();
    const EGL_NO_IMAGE_KHR: EGLImageKHR = std::ptr::null_mut();
    const EGL_NO_SYNC_KHR: EGLSyncKHR = std::ptr::null_mut();
    const EGL_FALSE: EGLBoolean = 0;

    const EGL_RED_SIZE: EGLint = 0x3024;
    const EGL_GREEN_SIZE: EGLint = 0x3023;
    const EGL_BLUE_SIZE: EGLint = 0x3022;
    const EGL_ALPHA_SIZE: EGLint = 0x3021;
    const EGL_SURFACE_TYPE: EGLint = 0x3033;
    const EGL_WINDOW_BIT: EGLint = 0x0004;
    const EGL_RENDERABLE_TYPE: EGLint = 0x3040;
    const EGL_OPENGL_ES3_BIT: EGLint = 0x0040;
    const EGL_CONTEXT_CLIENT_VERSION: EGLint = 0x3098;
    const EGL_NONE: EGLint = 0x3038;
    const EGL_WIDTH: EGLint = 0x3057;
    const EGL_HEIGHT: EGLint = 0x3056;
    const EGL_EXTENSIONS: EGLint = 0x3055;

    // EGL_EXT_image_dma_buf_import / modifiers + EGL_ANDROID_image_native_buffer + native fence
    const EGL_NATIVE_BUFFER_ANDROID: EGLenum = 0x3140;
    const EGL_SYNC_NATIVE_FENCE_ANDROID: EGLenum = 0x3144;
    const EGL_SYNC_NATIVE_FENCE_FD_ANDROID: EGLint = 0x3145;
    const EGL_IMAGE_PRESERVED_KHR: EGLint = 0x30D2;
    const EGL_TRUE: EGLint = 1;
    const EGL_LINUX_DMA_BUF_EXT: EGLenum = 0x3270;
    const EGL_LINUX_DRM_FOURCC_EXT: EGLint = 0x3271;
    const EGL_DMA_BUF_PLANE0_FD_EXT: EGLint = 0x3272;
    const EGL_DMA_BUF_PLANE0_OFFSET_EXT: EGLint = 0x3273;
    const EGL_DMA_BUF_PLANE0_PITCH_EXT: EGLint = 0x3274;
    const EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT: EGLint = 0x3443;
    const EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT: EGLint = 0x3444;

    // GLES3 constants
    const GL_TEXTURE_2D: c_uint = 0x0DE1;
    const GL_TEXTURE_EXTERNAL_OES: c_uint = 0x8D65;
    const GL_TEXTURE0: c_uint = 0x84C0;
    const GL_TEXTURE_MIN_FILTER: c_uint = 0x2801;
    const GL_TEXTURE_MAG_FILTER: c_uint = 0x2800;
    const GL_TEXTURE_WRAP_S: c_uint = 0x2802;
    const GL_TEXTURE_WRAP_T: c_uint = 0x2803;
    const GL_LINEAR: c_int = 0x2601;
    const GL_CLAMP_TO_EDGE: c_int = 0x812F;
    const GL_RGBA: c_uint = 0x1908;
    const GL_UNSIGNED_BYTE: c_uint = 0x1401;
    const GL_UNPACK_ALIGNMENT: c_uint = 0x0CF5;
    const GL_UNPACK_ROW_LENGTH: c_uint = 0x0CF2;
    const GL_UNPACK_SKIP_ROWS: c_uint = 0x0CF3;
    const GL_UNPACK_SKIP_PIXELS: c_uint = 0x0CF4;
    const GL_VERTEX_SHADER: c_uint = 0x8B31;
    const GL_FRAGMENT_SHADER: c_uint = 0x8B30;
    const GL_COMPILE_STATUS: c_uint = 0x8B81;
    const GL_LINK_STATUS: c_uint = 0x8B82;
    const GL_TRIANGLES: c_uint = 0x0004;
    const GL_COLOR_BUFFER_BIT: c_uint = 0x0000_4000;
    const GL_BLEND: c_uint = 0x0BE2;
    const GL_ONE: c_uint = 1;
    const GL_ONE_MINUS_SRC_ALPHA: c_uint = 0x0303;

    type FnEglCreateImageKhr = unsafe extern "C" fn(
        EGLDisplay,
        EGLContext,
        EGLenum,
        EGLClientBuffer,
        *const EGLint,
    ) -> EGLImageKHR;
    type FnEglDestroyImageKhr = unsafe extern "C" fn(EGLDisplay, EGLImageKHR) -> EGLBoolean;
    type FnGlEglImageTargetTexture2dOes = unsafe extern "C" fn(c_uint, EGLImageKHR);
    type FnEglGetNativeClientBufferAndroid = unsafe extern "C" fn(*const c_void) -> EGLClientBuffer;
    type FnEglCreateSyncKhr =
        unsafe extern "C" fn(EGLDisplay, EGLenum, *const EGLint) -> EGLSyncKHR;
    type FnEglDestroySyncKhr = unsafe extern "C" fn(EGLDisplay, EGLSyncKHR) -> EGLBoolean;
    type FnEglWaitSyncKhr = unsafe extern "C" fn(EGLDisplay, EGLSyncKHR, EGLint) -> EGLint;

    #[link(name = "EGL")]
    extern "C" {
        fn eglGetDisplay(display_id: *mut c_void) -> EGLDisplay;
        fn eglInitialize(dpy: EGLDisplay, major: *mut EGLint, minor: *mut EGLint) -> EGLBoolean;
        fn eglChooseConfig(
            dpy: EGLDisplay,
            attrib_list: *const EGLint,
            configs: *mut EGLConfig,
            config_size: EGLint,
            num_config: *mut EGLint,
        ) -> EGLBoolean;
        fn eglCreateContext(
            dpy: EGLDisplay,
            config: EGLConfig,
            share_context: EGLContext,
            attrib_list: *const EGLint,
        ) -> EGLContext;
        fn eglCreateWindowSurface(
            dpy: EGLDisplay,
            config: EGLConfig,
            win: *mut c_void,
            attrib_list: *const EGLint,
        ) -> EGLSurface;
        fn eglMakeCurrent(
            dpy: EGLDisplay,
            draw: EGLSurface,
            read: EGLSurface,
            ctx: EGLContext,
        ) -> EGLBoolean;
        fn eglSwapBuffers(dpy: EGLDisplay, surface: EGLSurface) -> EGLBoolean;
        fn eglSwapInterval(dpy: EGLDisplay, interval: EGLint) -> EGLBoolean;
        fn eglDestroySurface(dpy: EGLDisplay, surface: EGLSurface) -> EGLBoolean;
        fn eglDestroyContext(dpy: EGLDisplay, ctx: EGLContext) -> EGLBoolean;
        fn eglQuerySurface(
            dpy: EGLDisplay,
            surface: EGLSurface,
            attribute: EGLint,
            value: *mut EGLint,
        ) -> EGLBoolean;
        fn eglQueryString(dpy: EGLDisplay, name: EGLint) -> *const c_char;
        fn eglGetProcAddress(procname: *const c_char) -> *const c_void;
        fn eglGetError() -> EGLint;
    }

    #[link(name = "log")]
    extern "C" {
        fn __android_log_write(prio: c_int, tag: *const c_char, text: *const c_char) -> c_int;
    }

    fn egl_log(msg: &str) {
        if let (Ok(tag), Ok(text)) = (
            std::ffi::CString::new("WaylandBridgeEGL"),
            std::ffi::CString::new(msg),
        ) {
            unsafe {
                __android_log_write(4 /* ANDROID_LOG_INFO */, tag.as_ptr(), text.as_ptr());
            }
        }
    }

    #[link(name = "GLESv3")]
    extern "C" {
        fn glCreateShader(ty: c_uint) -> c_uint;
        fn glShaderSource(
            shader: c_uint,
            count: c_int,
            string: *const *const c_char,
            length: *const c_int,
        );
        fn glCompileShader(shader: c_uint);
        fn glGetShaderiv(shader: c_uint, pname: c_uint, params: *mut c_int);
        fn glDeleteShader(shader: c_uint);
        fn glCreateProgram() -> c_uint;
        fn glAttachShader(program: c_uint, shader: c_uint);
        fn glLinkProgram(program: c_uint);
        fn glGetProgramiv(program: c_uint, pname: c_uint, params: *mut c_int);
        fn glDeleteProgram(program: c_uint);
        fn glUseProgram(program: c_uint);
        fn glGetUniformLocation(program: c_uint, name: *const c_char) -> c_int;
        fn glUniform1i(location: c_int, v0: c_int);
        fn glGenTextures(n: c_int, textures: *mut c_uint);
        fn glDeleteTextures(n: c_int, textures: *const c_uint);
        fn glActiveTexture(texture: c_uint);
        fn glBindTexture(target: c_uint, texture: c_uint);
        fn glTexParameteri(target: c_uint, pname: c_uint, param: c_int);
        fn glPixelStorei(pname: c_uint, param: c_int);
        fn glTexImage2D(
            target: c_uint,
            level: c_int,
            internalformat: c_int,
            width: c_int,
            height: c_int,
            border: c_int,
            format: c_uint,
            ty: c_uint,
            pixels: *const c_void,
        );
        fn glTexSubImage2D(
            target: c_uint,
            level: c_int,
            xoffset: c_int,
            yoffset: c_int,
            width: c_int,
            height: c_int,
            format: c_uint,
            ty: c_uint,
            pixels: *const c_void,
        );
        fn glViewport(x: c_int, y: c_int, width: c_int, height: c_int);
        fn glClearColor(r: f32, g: f32, b: f32, a: f32);
        fn glClear(mask: c_uint);
        fn glDrawArrays(mode: c_uint, first: c_int, count: c_int);
        fn glEnable(cap: c_uint);
        fn glDisable(cap: c_uint);
        fn glBlendFunc(sfactor: c_uint, dfactor: c_uint);
    }

    const VERT_SRC: &[u8] = b"#version 300 es\n\
        out vec2 v_uv;\n\
        void main() {\n\
            vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);\n\
            v_uv = vec2((pos.x + 1.0) * 0.5, 1.0 - (pos.y + 1.0) * 0.5);\n\
            gl_Position = vec4(pos, 0.0, 1.0);\n\
        }\n\0";

    const FRAG_SHM_SRC: &[u8] = b"#version 300 es\n\
        precision mediump float;\n\
        in vec2 v_uv;\n\
        uniform sampler2D u_tex;\n\
        uniform int u_swizzle;\n\
        out vec4 o_color;\n\
        void main() {\n\
            vec2 uv = (u_swizzle >= 8) ? vec2(v_uv.x, 1.0 - v_uv.y) : v_uv;\n\
            int sw = u_swizzle & 7;\n\
            vec4 c = texture(u_tex, uv);\n\
            if (sw == 1) { o_color = c.bgra; }\n\
            else if (sw == 2) { o_color = vec4(c.bgr, 1.0); }\n\
            else if (sw == 3) { o_color = vec4(c.rgb, 1.0); }\n\
            else { o_color = c; }\n\
        }\n\0";

    const FRAG_EXT_SRC: &[u8] = b"#version 300 es\n\
        #extension GL_OES_EGL_image_external_essl3 : require\n\
        precision mediump float;\n\
        in vec2 v_uv;\n\
        uniform samplerExternalOES u_tex;\n\
        uniform int u_swizzle;\n\
        out vec4 o_color;\n\
        void main() {\n\
            vec2 uv = (u_swizzle >= 8) ? vec2(v_uv.x, 1.0 - v_uv.y) : v_uv;\n\
            int sw = u_swizzle & 7;\n\
            vec4 c = texture(u_tex, uv);\n\
            if (sw == 1) { o_color = c.bgra; }\n\
            else if (sw == 2) { o_color = vec4(c.bgr, 1.0); }\n\
            else if (sw == 3) { o_color = vec4(c.rgb, 1.0); }\n\
            else { o_color = c; }\n\
        }\n\0";

    struct CachedOverlayTex {
        tex: c_uint,
        w: i32,
        h: i32,
    }

    struct MappedDmabuf {
        ptr: *mut c_void,
        len: usize,
    }

    thread_local! {
        static CURRENT_EGL: std::cell::Cell<(usize, usize)> = const { std::cell::Cell::new((0, 0)) };
    }

    pub struct EglPresenter {
        display: EGLDisplay,
        context: EGLContext,
        surface: EGLSurface,
        shm_prog: c_uint,
        shm_u_tex: c_int,
        shm_u_swizzle: c_int,
        // Ping-pong texture pair: full-frame uploads alternate textures to avoid stalling
        // the GPU on an in-flight draw; partial-damage updates patch the active texture.
        shm_tex: [c_uint; 2],
        shm_tex_idx: usize,
        shm_tex_dims: [(i32, i32); 2],
        popup_tex: c_uint,
        overlay_tex_cache: std::collections::HashMap<u64, CachedOverlayTex>,
        ext_prog: c_uint,
        ext_u_tex: c_int,
        ext_u_swizzle: c_int,
        ext_tex: c_uint,
        // Persistent EGLImageKHR cache keyed by wl_buffer id (zero create/destroy churn per frame!)
        image_cache: std::collections::HashMap<u64, EGLImageKHR>,
        // Persistent mmap cache for linear Turnip DMA-BUFs when EGL lacks EGL_EXT_image_dma_buf_import
        // (eliminates per-frame mmap/munmap page-fault & 8-core TLB shootdown overhead!)
        dmabuf_map_cache: std::collections::HashMap<u64, MappedDmabuf>,
        has_dmabuf_import: bool,
        has_dmabuf_modifiers: bool,
        egl_create_image: Option<FnEglCreateImageKhr>,
        egl_destroy_image: Option<FnEglDestroyImageKhr>,
        gl_egl_image_target_tex2d: Option<FnGlEglImageTargetTexture2dOes>,
        egl_get_native_client_buffer: Option<FnEglGetNativeClientBufferAndroid>,
        egl_create_sync: Option<FnEglCreateSyncKhr>,
        egl_destroy_sync: Option<FnEglDestroySyncKhr>,
        egl_wait_sync: Option<FnEglWaitSyncKhr>,
    }

    // SAFETY: Each EglPresenter is owned and invoked exclusively on the compositor thread.
    unsafe impl Send for EglPresenter {}

    impl EglPresenter {
        pub unsafe fn new(native_window: *mut c_void) -> Option<Self> {
            let display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
            if display == EGL_NO_DISPLAY {
                return None;
            }
            let mut major = 0;
            let mut minor = 0;
            if eglInitialize(display, &mut major, &mut minor) == EGL_FALSE {
                return None;
            }

            let cfg_attrs = [
                EGL_RENDERABLE_TYPE,
                EGL_OPENGL_ES3_BIT,
                EGL_SURFACE_TYPE,
                EGL_WINDOW_BIT,
                EGL_RED_SIZE,
                8,
                EGL_GREEN_SIZE,
                8,
                EGL_BLUE_SIZE,
                8,
                EGL_ALPHA_SIZE,
                8,
                EGL_NONE,
            ];
            let mut config: EGLConfig = std::ptr::null_mut();
            let mut num_cfg = 0;
            if eglChooseConfig(display, cfg_attrs.as_ptr(), &mut config, 1, &mut num_cfg)
                == EGL_FALSE
                || num_cfg < 1
            {
                return None;
            }

            let ctx_attrs = [EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE];
            let context = eglCreateContext(display, config, EGL_NO_CONTEXT, ctx_attrs.as_ptr());
            if context == EGL_NO_CONTEXT {
                return None;
            }

            let surface = eglCreateWindowSurface(display, config, native_window, std::ptr::null());
            if surface == EGL_NO_SURFACE {
                eglDestroyContext(display, context);
                return None;
            }

            if eglMakeCurrent(display, surface, surface, context) == EGL_FALSE {
                CURRENT_EGL.with(|c| c.set((0, 0)));
                eglDestroySurface(display, surface);
                eglDestroyContext(display, context);
                return None;
            }
            CURRENT_EGL.with(|c| c.set((surface as usize, context as usize)));
            // Use swap interval 0 so eglSwapBuffers never stalls the single Wayland compositor
            // loop waiting for SurfaceFlinger VSync (BLASTBufferQueue already triple-buffers
            // and VSync-locks display presentation automatically).
            let _ = eglSwapInterval(display, 0);

            let shm_prog = build_program(VERT_SRC, FRAG_SHM_SRC);
            if shm_prog == 0 {
                eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                eglDestroySurface(display, surface);
                eglDestroyContext(display, context);
                return None;
            }
            let shm_u_tex = glGetUniformLocation(shm_prog, b"u_tex\0".as_ptr() as *const c_char);
            let shm_u_swizzle =
                glGetUniformLocation(shm_prog, b"u_swizzle\0".as_ptr() as *const c_char);

            let ext_prog = build_program(VERT_SRC, FRAG_EXT_SRC);
            let (ext_u_tex, ext_u_swizzle) = if ext_prog != 0 {
                (
                    glGetUniformLocation(ext_prog, b"u_tex\0".as_ptr() as *const c_char),
                    glGetUniformLocation(ext_prog, b"u_swizzle\0".as_ptr() as *const c_char),
                )
            } else {
                (-1, -1)
            };

            let mut texs = [0u32; 4];
            glGenTextures(4, texs.as_mut_ptr());
            let shm_tex = [texs[0], texs[1]];
            let ext_tex = texs[2];
            let popup_tex = texs[3];

            for &t in &shm_tex {
                glBindTexture(GL_TEXTURE_2D, t);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            }

            glBindTexture(GL_TEXTURE_2D, popup_tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            glBindTexture(GL_TEXTURE_EXTERNAL_OES, ext_tex);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            let ext_str = eglQueryString(display, EGL_EXTENSIONS);
            let (has_dmabuf_import, has_dmabuf_modifiers) = if !ext_str.is_null() {
                let s = CStr::from_ptr(ext_str).to_string_lossy();
                (
                    s.contains("EGL_EXT_image_dma_buf_import"),
                    s.contains("EGL_EXT_image_dma_buf_import_modifiers"),
                )
            } else {
                (false, false)
            };

            let egl_create_image = {
                let p = eglGetProcAddress(b"eglCreateImageKHR\0".as_ptr() as *const c_char);
                if p.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*const c_void, FnEglCreateImageKhr>(p))
                }
            };
            let egl_destroy_image = {
                let p = eglGetProcAddress(b"eglDestroyImageKHR\0".as_ptr() as *const c_char);
                if p.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*const c_void, FnEglDestroyImageKhr>(p))
                }
            };
            let gl_egl_image_target_tex2d = {
                let p = eglGetProcAddress(
                    b"glEGLImageTargetTexture2DOES\0".as_ptr() as *const c_char,
                );
                if p.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<
                        *const c_void,
                        FnGlEglImageTargetTexture2dOes,
                    >(p))
                }
            };

            let egl_get_native_client_buffer = {
                let p = eglGetProcAddress(
                    b"eglGetNativeClientBufferANDROID\0".as_ptr() as *const c_char,
                );
                if p.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<
                        *const c_void,
                        FnEglGetNativeClientBufferAndroid,
                    >(p))
                }
            };
            let egl_create_sync = {
                let p = eglGetProcAddress(b"eglCreateSyncKHR\0".as_ptr() as *const c_char);
                if p.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*const c_void, FnEglCreateSyncKhr>(p))
                }
            };
            let egl_destroy_sync = {
                let p = eglGetProcAddress(b"eglDestroySyncKHR\0".as_ptr() as *const c_char);
                if p.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*const c_void, FnEglDestroySyncKhr>(p))
                }
            };
            let egl_wait_sync = {
                let p = eglGetProcAddress(b"eglWaitSyncKHR\0".as_ptr() as *const c_char);
                if p.is_null() {
                    None
                } else {
                    Some(std::mem::transmute::<*const c_void, FnEglWaitSyncKhr>(p))
                }
            };

            Some(Self {
                display,
                context,
                surface,
                shm_prog,
                shm_u_tex,
                shm_u_swizzle,
                shm_tex,
                shm_tex_idx: 0,
                shm_tex_dims: [(0, 0), (0, 0)],
                popup_tex,
                overlay_tex_cache: std::collections::HashMap::new(),
                ext_prog,
                ext_u_tex,
                ext_u_swizzle,
                ext_tex,
                image_cache: std::collections::HashMap::new(),
                dmabuf_map_cache: std::collections::HashMap::new(),
                has_dmabuf_import,
                has_dmabuf_modifiers,
                egl_create_image,
                egl_destroy_image,
                gl_egl_image_target_tex2d,
                egl_get_native_client_buffer,
                egl_create_sync,
                egl_destroy_sync,
                egl_wait_sync,
            })
        }

        pub fn evict_buffer(&mut self, buffer_key: u64) {
            if let Some(img) = self.image_cache.remove(&buffer_key) {
                if let Some(destroy_img) = self.egl_destroy_image {
                    unsafe {
                        destroy_img(self.display, img);
                    }
                }
            }
            if let Some(mapped) = self.dmabuf_map_cache.remove(&buffer_key) {
                unsafe {
                    libc::munmap(mapped.ptr, mapped.len);
                }
            }
        }

        pub fn evict_overlay_surface(&mut self, surface_key: u64) {
            if let Some(entry) = self.overlay_tex_cache.remove(&surface_key) {
                unsafe {
                    if self.make_current() {
                        glDeleteTextures(1, &entry.tex);
                    }
                }
            }
        }

        #[allow(clippy::too_many_arguments)]
        pub fn present_shm(
            &mut self,
            src: &[u8],
            width: i32,
            height: i32,
            stride: i32,
            format: ShmPixelFormat,
            damage: Option<DamageRect>,
            flip_y: bool,
            overlays: &[PopupOverlay<'_>],
        ) -> bool {
            if width <= 0 || height <= 0 || stride < width * 4 {
                return false;
            }
            let needed = (height as usize).saturating_mul(stride as usize);
            if src.len() < needed {
                return false;
            }

            unsafe {
                if !self.make_current() {
                    return false;
                }

                let (surf_w, surf_h) = self.surface_size(width, height);
                let (dst_x, dst_y_top, dst_w, dst_h) =
                    compute_fit_rect(surf_w, surf_h, width, height);
                if dst_x != 0 || dst_y_top != 0 || dst_w != surf_w || dst_h != surf_h {
                    glViewport(0, 0, surf_w, surf_h);
                    glClearColor(0.0, 0.0, 0.0, 1.0);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
                glViewport(dst_x, surf_h - dst_y_top - dst_h, dst_w, dst_h);

                let clamped_damage = damage.and_then(|r| r.clamp(width, height));
                let is_full_update = match clamped_damage {
                    None => true,
                    Some(r) => r.x == 0 && r.y == 0 && r.width == width && r.height == height,
                };
                if is_full_update {
                    self.shm_tex_idx ^= 1;
                }
                let idx = self.shm_tex_idx;
                let tex = self.shm_tex[idx];

                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, tex);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);

                if self.shm_tex_dims[idx] != (width, height) {
                    glTexImage2D(
                        GL_TEXTURE_2D,
                        0,
                        GL_RGBA as c_int,
                        width,
                        height,
                        0,
                        GL_RGBA,
                        GL_UNSIGNED_BYTE,
                        src.as_ptr() as *const c_void,
                    );
                    self.shm_tex_dims[idx] = (width, height);
                } else if let Some(rect) = clamped_damage.filter(|_| !is_full_update) {
                    // Partial damage upload: upload ONLY the dirty sub-rectangle to GPU!
                    glPixelStorei(GL_UNPACK_SKIP_PIXELS, rect.x);
                    glPixelStorei(GL_UNPACK_SKIP_ROWS, rect.y);
                    glTexSubImage2D(
                        GL_TEXTURE_2D,
                        0,
                        rect.x,
                        rect.y,
                        rect.width,
                        rect.height,
                        GL_RGBA,
                        GL_UNSIGNED_BYTE,
                        src.as_ptr() as *const c_void,
                    );
                    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
                    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
                } else {
                    glTexSubImage2D(
                        GL_TEXTURE_2D,
                        0,
                        0,
                        0,
                        width,
                        height,
                        GL_RGBA,
                        GL_UNSIGNED_BYTE,
                        src.as_ptr() as *const c_void,
                    );
                }
                glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

                let mut swizzle = match format {
                    ShmPixelFormat::Argb8888 => 1,
                    ShmPixelFormat::Xrgb8888 => 2,
                    ShmPixelFormat::Xbgr8888 => 3,
                    ShmPixelFormat::Abgr8888 => 0,
                };
                if flip_y {
                    swizzle |= 8;
                }

                glUseProgram(self.shm_prog);
                glUniform1i(self.shm_u_tex, 0);
                glUniform1i(self.shm_u_swizzle, swizzle);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                self.draw_overlays(
                    overlays,
                    surf_w,
                    surf_h,
                    dst_x,
                    dst_y_top,
                    dst_w,
                    dst_h,
                    width,
                    height,
                );
                eglSwapBuffers(self.display, self.surface) != EGL_FALSE
            }
        }

        unsafe fn get_or_create_egl_image(&mut self, info: &DmabufPresentInfo) -> Option<(EGLImageKHR, i32)> {
            let create_img = self.egl_create_image?;
            if let Some(&cached) = self.image_cache.get(&info.buffer_key) {
                let swizzle = if info.ahb.is_some() {
                    drm_to_swizzle(info.drm_format)
                } else {
                    0
                };
                return Some((cached, swizzle));
            }

            // Fast Path 1: Zero-copy AHardwareBuffer -> EGL_NATIVE_BUFFER_ANDROID (Adreno/Mali/PowerVR native!)
            if let (Some(ref ahb), Some(get_native_buf)) =
                (&info.ahb, self.egl_get_native_client_buffer)
            {
                let client_buf = get_native_buf(ahb.as_ptr());
                if !client_buf.is_null() {
                    let attrs = [EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE];
                    let img = create_img(
                        self.display,
                        EGL_NO_CONTEXT,
                        EGL_NATIVE_BUFFER_ANDROID,
                        client_buf,
                        attrs.as_ptr(),
                    );
                    if img != EGL_NO_IMAGE_KHR {
                        if self.image_cache.len() > 64 {
                            self.clear_image_cache();
                for (_, mapped) in self.dmabuf_map_cache.drain() {
                    libc::munmap(mapped.ptr, mapped.len);
                }
                        }
                        self.image_cache.insert(info.buffer_key, img);
                        egl_log(&format!(
                            "ZERO-COPY AHB EGLImageKHR cached buf={} {}x{} stride={} fmt=0x{:08x}",
                            info.buffer_key, info.width, info.height, info.stride, info.drm_format
                        ));
                        return Some((img, drm_to_swizzle(info.drm_format)));
                    } else {
                        egl_log(&format!(
                            "AHB EGL_NATIVE_BUFFER_ANDROID failed err=0x{:x} {}x{}",
                            eglGetError(),
                            info.width,
                            info.height
                        ));
                    }
                }
            }

            // Fast Path 2: Direct zero-copy EGL_EXT_image_dma_buf_import (devices exposing it)
            if !self.has_dmabuf_import {
                return None;
            }
            let mut attrs = Vec::with_capacity(18);
            attrs.extend_from_slice(&[
                EGL_WIDTH,
                info.width,
                EGL_HEIGHT,
                info.height,
                EGL_LINUX_DRM_FOURCC_EXT,
                info.drm_format as EGLint,
                EGL_DMA_BUF_PLANE0_FD_EXT,
                info.fd,
                EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                info.offset as EGLint,
                EGL_DMA_BUF_PLANE0_PITCH_EXT,
                info.stride as EGLint,
            ]);
            if self.has_dmabuf_modifiers && info.modifier != DRM_FORMAT_MOD_INVALID {
                attrs.extend_from_slice(&[
                    EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
                    (info.modifier & 0xffff_ffff) as EGLint,
                    EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                    (info.modifier >> 32) as EGLint,
                ]);
            }
            attrs.push(EGL_NONE);

            let img = create_img(
                self.display,
                EGL_NO_CONTEXT,
                EGL_LINUX_DMA_BUF_EXT,
                std::ptr::null_mut(),
                attrs.as_ptr(),
            );
            if img != EGL_NO_IMAGE_KHR {
                if self.image_cache.len() > 64 {
                    self.clear_image_cache();
                for (_, mapped) in self.dmabuf_map_cache.drain() {
                    libc::munmap(mapped.ptr, mapped.len);
                }
                }
                self.image_cache.insert(info.buffer_key, img);
                egl_log(&format!(
                    "ZERO-COPY DMABUF EGLImageKHR cached buf={} {}x{} stride={} fmt=0x{:08x}",
                    info.buffer_key, info.width, info.height, info.stride, info.drm_format
                ));
                return Some((img, 0));
            }
            None
        }

        unsafe fn clear_image_cache(&mut self) {
            if let Some(destroy_img) = self.egl_destroy_image {
                for (_, img) in self.image_cache.drain() {
                    destroy_img(self.display, img);
                }
            } else {
                self.image_cache.clear();
            }
        }

        #[allow(clippy::too_many_arguments)]
        unsafe fn draw_overlays(
            &mut self,
            overlays: &[PopupOverlay<'_>],
            surf_w: i32,
            surf_h: i32,
            dst_x: i32,
            dst_y_top: i32,
            dst_w: i32,
            dst_h: i32,
            base_w: i32,
            base_h: i32,
        ) {
            if overlays.is_empty() || base_w <= 0 || base_h <= 0 {
                return;
            }
            let sx = dst_w as f32 / base_w as f32;
            let sy = dst_h as f32 / base_h as f32;
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

            for ov in overlays {
                if ov.width <= 0 || ov.height <= 0 {
                    continue;
                }
                let vx = dst_x + (ov.x as f32 * sx).round() as i32;
                let vw = (ov.width as f32 * sx).round() as i32;
                let vh = (ov.height as f32 * sy).round() as i32;
                let vy = surf_h - (dst_y_top + (ov.y as f32 * sy).round() as i32) - vh;
                glViewport(vx, vy, vw, vh);

                match &ov.source {
                    OverlaySource::Shm {
                        pixels,
                        stride,
                        format,
                        damage,
                        flip_y,
                    } => {
                        if *stride < ov.width * 4 {
                            continue;
                        }
                        let needed = (ov.height as usize).saturating_mul(*stride as usize);
                        if pixels.len() < needed {
                            continue;
                        }
                        // Reuse a persistent GL texture per overlay surface (zero reallocation per frame!)
                        let entry = self.overlay_tex_cache.entry(ov.surface_key).or_insert_with(|| {
                            let mut t = 0u32;
                            glGenTextures(1, &mut t);
                            glBindTexture(GL_TEXTURE_2D, t);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                            CachedOverlayTex { tex: t, w: 0, h: 0 }
                        });

                        glActiveTexture(GL_TEXTURE0);
                        glBindTexture(GL_TEXTURE_2D, entry.tex);
                        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                        glPixelStorei(GL_UNPACK_ROW_LENGTH, *stride / 4);

                        if entry.w != ov.width || entry.h != ov.height {
                            glTexImage2D(
                                GL_TEXTURE_2D,
                                0,
                                GL_RGBA as c_int,
                                ov.width,
                                ov.height,
                                0,
                                GL_RGBA,
                                GL_UNSIGNED_BYTE,
                                pixels.as_ptr() as *const c_void,
                            );
                            entry.w = ov.width;
                            entry.h = ov.height;
                        } else if let Some(rect) = damage.and_then(|r| r.clamp(ov.width, ov.height))
                        {
                            glPixelStorei(GL_UNPACK_SKIP_PIXELS, rect.x);
                            glPixelStorei(GL_UNPACK_SKIP_ROWS, rect.y);
                            glTexSubImage2D(
                                GL_TEXTURE_2D,
                                0,
                                rect.x,
                                rect.y,
                                rect.width,
                                rect.height,
                                GL_RGBA,
                                GL_UNSIGNED_BYTE,
                                pixels.as_ptr() as *const c_void,
                            );
                            glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
                            glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
                        } else {
                            glTexSubImage2D(
                                GL_TEXTURE_2D,
                                0,
                                0,
                                0,
                                ov.width,
                                ov.height,
                                GL_RGBA,
                                GL_UNSIGNED_BYTE,
                                pixels.as_ptr() as *const c_void,
                            );
                        }
                        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

                        let mut swizzle = match format {
                            ShmPixelFormat::Argb8888 => 1,
                            ShmPixelFormat::Xrgb8888 => 2,
                            ShmPixelFormat::Xbgr8888 => 3,
                            ShmPixelFormat::Abgr8888 => 0,
                        };
                        if *flip_y {
                            swizzle |= 8;
                        }
                        glUseProgram(self.shm_prog);
                        glUniform1i(self.shm_u_tex, 0);
                        glUniform1i(self.shm_u_swizzle, swizzle);
                        glDrawArrays(GL_TRIANGLES, 0, 3);
                    }
                    OverlaySource::Ahb {
                        ahb,
                        token_id,
                        flip_y,
                        opaque,
                    } => {
                        if let (Some(create_img), Some(get_client_buf), Some(bind_img)) = (
                            self.egl_create_image,
                            self.egl_get_native_client_buffer,
                            self.gl_egl_image_target_tex2d,
                        ) {
                            if self.ext_prog != 0 {
                                let cache_key = *token_id | (1u64 << 63);
                                let img = if let Some(&cached) = self.image_cache.get(&cache_key) {
                                    Some(cached)
                                } else {
                                    let cb = get_client_buf(ahb.as_ptr());
                                    if !cb.is_null() {
                                        let attrs = [EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE];
                                        let created = create_img(
                                            self.display,
                                            EGL_NO_CONTEXT,
                                            EGL_NATIVE_BUFFER_ANDROID,
                                            cb,
                                            attrs.as_ptr(),
                                        );
                                        if created != EGL_NO_IMAGE_KHR {
                                            if self.image_cache.len() > 64 {
                                                self.clear_image_cache();
                                            }
                                            self.image_cache.insert(cache_key, created);
                                            egl_log(&format!(
                                                "ZERO-COPY VirGL AHB overlay EGLImageKHR cached tok={} {}x{}",
                                                token_id, ahb.width, ahb.height
                                            ));
                                            Some(created)
                                        } else {
                                            None
                                        }
                                    } else {
                                        None
                                    }
                                };
                                if let Some(img) = img {
                                    if let Some(fence) = ahb.take_fence() {
                                        self.wait_native_fence(fence);
                                    }
                                    glActiveTexture(GL_TEXTURE0);
                                    glBindTexture(GL_TEXTURE_EXTERNAL_OES, self.ext_tex);
                                    bind_img(GL_TEXTURE_EXTERNAL_OES, img);
                                    let swizzle = (if *opaque { 3 } else { 0 })
                                        | (if *flip_y { 8 } else { 0 });
                                    glUseProgram(self.ext_prog);
                                    glUniform1i(self.ext_u_tex, 0);
                                    glUniform1i(self.ext_u_swizzle, swizzle);
                                    glDrawArrays(GL_TRIANGLES, 0, 3);
                                }
                            }
                        }
                    }
                    OverlaySource::Dmabuf(db) => {
                        if let (Some(bind_img), true) =
                            (self.gl_egl_image_target_tex2d, self.ext_prog != 0)
                        {
                            if let Some((img, swizzle)) = self.get_or_create_egl_image(db) {
                                glActiveTexture(GL_TEXTURE0);
                                glBindTexture(GL_TEXTURE_EXTERNAL_OES, self.ext_tex);
                                bind_img(GL_TEXTURE_EXTERNAL_OES, img);
                                glUseProgram(self.ext_prog);
                                glUniform1i(self.ext_u_tex, 0);
                                glUniform1i(self.ext_u_swizzle, swizzle);
                                glDrawArrays(GL_TRIANGLES, 0, 3);
                                continue;
                            }
                        }
                        // Fallback: persistent cached mmap + DMA_BUF_IOCTL_SYNC + cached GL texture
                        // so linear Turnip/Zink dmabuf subsurfaces stay coherent with zero mmap churn.
                        let byte_len =
                            (db.height.max(0) as usize).saturating_mul(db.stride as usize);
                        let total_len = (db.offset as usize).saturating_add(byte_len);
                        if total_len == 0 {
                            continue;
                        }
                        const DMA_BUF_IOCTL_SYNC: libc::c_ulong = 0x4008_6200;
                        const DMA_BUF_SYNC_READ: u64 = 1 << 0;
                        const DMA_BUF_SYNC_START: u64 = 0 << 2;
                        const DMA_BUF_SYNC_END: u64 = 1 << 2;
                        let ptr = match self.dmabuf_map_cache.get(&db.buffer_key) {
                            Some(entry) if entry.len >= total_len => entry.ptr,
                            _ => {
                                if let Some(old) = self.dmabuf_map_cache.remove(&db.buffer_key) {
                                    libc::munmap(old.ptr, old.len);
                                }
                                if self.dmabuf_map_cache.len() >= 32 {
                                    for (_, old) in self.dmabuf_map_cache.drain() {
                                        libc::munmap(old.ptr, old.len);
                                    }
                                }
                                let mapped = libc::mmap(
                                    std::ptr::null_mut(),
                                    total_len,
                                    libc::PROT_READ,
                                    libc::MAP_SHARED,
                                    db.fd,
                                    0,
                                );
                                if mapped == libc::MAP_FAILED {
                                    continue;
                                }
                                self.dmabuf_map_cache.insert(
                                    db.buffer_key,
                                    MappedDmabuf {
                                        ptr: mapped,
                                        len: total_len,
                                    },
                                );
                                mapped
                            }
                        };
                        let mut sync_start: u64 = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
                        libc::ioctl(db.fd, DMA_BUF_IOCTL_SYNC as _, &mut sync_start as *mut u64);

                        let entry = self.overlay_tex_cache.entry(ov.surface_key).or_insert_with(|| {
                            let mut t = 0u32;
                            glGenTextures(1, &mut t);
                            glBindTexture(GL_TEXTURE_2D, t);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                            CachedOverlayTex { tex: t, w: 0, h: 0 }
                        });
                        glActiveTexture(GL_TEXTURE0);
                        glBindTexture(GL_TEXTURE_2D, entry.tex);
                        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                        glPixelStorei(GL_UNPACK_ROW_LENGTH, (db.stride / 4) as c_int);
                        let src_ptr = (ptr as *const u8).add(db.offset as usize) as *const c_void;
                        if entry.w != db.width || entry.h != db.height {
                            glTexImage2D(
                                GL_TEXTURE_2D,
                                0,
                                GL_RGBA as c_int,
                                db.width,
                                db.height,
                                0,
                                GL_RGBA,
                                GL_UNSIGNED_BYTE,
                                src_ptr,
                            );
                            entry.w = db.width;
                            entry.h = db.height;
                        } else {
                            glTexSubImage2D(
                                GL_TEXTURE_2D,
                                0,
                                0,
                                0,
                                db.width,
                                db.height,
                                GL_RGBA,
                                GL_UNSIGNED_BYTE,
                                src_ptr,
                            );
                        }
                        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
                        let mut sync_end: u64 = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                        libc::ioctl(db.fd, DMA_BUF_IOCTL_SYNC as _, &mut sync_end as *mut u64);

                        glUseProgram(self.shm_prog);
                        glUniform1i(self.shm_u_tex, 0);
                        glUniform1i(self.shm_u_swizzle, drm_to_swizzle(db.drm_format));
                        glDrawArrays(GL_TRIANGLES, 0, 3);
                    }
                }
            }
            glViewport(0, 0, surf_w, surf_h);
            glDisable(GL_BLEND);
        }

        /// Zero-copy GPU presentation via cached `EGLImageKHR` (`EGL_NATIVE_BUFFER_ANDROID`
        /// for `AHardwareBuffer` or `EGL_EXT_image_dma_buf_import` for raw DMA-BUF) ->
        /// `GL_TEXTURE_EXTERNAL_OES`, with automatic linear mmap fallback.
        unsafe fn wait_native_fence(&self, fence: std::os::fd::OwnedFd) {
            use std::os::fd::IntoRawFd;
            if let (Some(create_sync), Some(wait_sync), Some(destroy_sync)) =
                (self.egl_create_sync, self.egl_wait_sync, self.egl_destroy_sync)
            {
                let raw_fd = fence.into_raw_fd();
                let attrs = [EGL_SYNC_NATIVE_FENCE_FD_ANDROID, raw_fd, EGL_NONE];
                let sync = create_sync(
                    self.display,
                    EGL_SYNC_NATIVE_FENCE_ANDROID,
                    attrs.as_ptr(),
                );
                if sync != EGL_NO_SYNC_KHR {
                    // EGL took ownership of raw_fd; insert pure GPU-side wait (zero CPU stall).
                    wait_sync(self.display, sync, 0);
                    destroy_sync(self.display, sync);
                } else {
                    libc::close(raw_fd);
                }
            }
        }

        /// Zero-copy GPU->GPU presentation of a VirGL/Venus `AHardwareBuffer` registered over
        /// `lar-ahb.sock`. Zero `glReadPixels`, zero CPU swizzle, zero `glTexSubImage2D`.
        pub fn present_ahb(
            &mut self,
            ahb: &Arc<AhbBuffer>,
            token_id: u64,
            flip_y: bool,
            opaque: bool,
            overlays: &[PopupOverlay<'_>],
        ) -> bool {
            let (Some(create_img), Some(get_client_buf), Some(bind_img)) = (
                self.egl_create_image,
                self.egl_get_native_client_buffer,
                self.gl_egl_image_target_tex2d,
            ) else {
                return false;
            };
            if self.ext_prog == 0 || ahb.width <= 0 || ahb.height <= 0 {
                return false;
            }
            let cache_key = token_id | (1u64 << 63);
            unsafe {
                if !self.make_current() {
                    return false;
                }
                let img = if let Some(&cached) = self.image_cache.get(&cache_key) {
                    cached
                } else {
                    let client_buf = get_client_buf(ahb.as_ptr());
                    if client_buf.is_null() {
                        return false;
                    }
                    let attrs = [EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE];
                    let created = create_img(
                        self.display,
                        EGL_NO_CONTEXT,
                        EGL_NATIVE_BUFFER_ANDROID,
                        client_buf,
                        attrs.as_ptr(),
                    );
                    if created == EGL_NO_IMAGE_KHR {
                        egl_log(&format!(
                            "ZERO-COPY VirGL AHB EGLImage FAILED err=0x{:x} tok={} {}x{}",
                            eglGetError(),
                            token_id,
                            ahb.width,
                            ahb.height
                        ));
                        return false;
                    }
                    if self.image_cache.len() > 64 {
                        self.clear_image_cache();
                    }
                    self.image_cache.insert(cache_key, created);
                    egl_log(&format!(
                        "ZERO-COPY VirGL AHB EGLImageKHR cached tok={} {}x{}",
                        token_id, ahb.width, ahb.height
                    ));
                    created
                };

                if let Some(fence) = ahb.take_fence() {
                    self.wait_native_fence(fence);
                }

                let (surf_w, surf_h) = self.surface_size(ahb.width, ahb.height);
                let (dst_x, dst_y_top, dst_w, dst_h) =
                    compute_fit_rect(surf_w, surf_h, ahb.width, ahb.height);
                if dst_x != 0 || dst_y_top != 0 || dst_w != surf_w || dst_h != surf_h {
                    glViewport(0, 0, surf_w, surf_h);
                    glClearColor(0.0, 0.0, 0.0, 1.0);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
                glViewport(dst_x, surf_h - dst_y_top - dst_h, dst_w, dst_h);

                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_EXTERNAL_OES, self.ext_tex);
                bind_img(GL_TEXTURE_EXTERNAL_OES, img);

                let swizzle = (if opaque { 3 } else { 0 }) | (if flip_y { 8 } else { 0 });
                glUseProgram(self.ext_prog);
                glUniform1i(self.ext_u_tex, 0);
                glUniform1i(self.ext_u_swizzle, swizzle);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                self.draw_overlays(
                    overlays,
                    surf_w,
                    surf_h,
                    dst_x,
                    dst_y_top,
                    dst_w,
                    dst_h,
                    ahb.width,
                    ahb.height,
                );
                eglSwapBuffers(self.display, self.surface) != EGL_FALSE
            }
        }

        pub fn present_dmabuf(
            &mut self,
            info: &DmabufPresentInfo,
            damage: Option<DamageRect>,
            overlays: &[PopupOverlay<'_>],
        ) -> bool {
            if info.width <= 0 || info.height <= 0 || info.fd < 0 {
                return false;
            }

            if (info.ahb.is_some() || self.has_dmabuf_import)
                && self.gl_egl_image_target_tex2d.is_some()
                && self.ext_prog != 0
            {
                let bind_img = self.gl_egl_image_target_tex2d.unwrap();
                unsafe {
                    if self.make_current() {
                        if let Some((img, swizzle)) = self.get_or_create_egl_image(info) {
                            let (surf_w, surf_h) = self.surface_size(info.width, info.height);
                            let (dst_x, dst_y_top, dst_w, dst_h) =
                                compute_fit_rect(surf_w, surf_h, info.width, info.height);
                            if dst_x != 0 || dst_y_top != 0 || dst_w != surf_w || dst_h != surf_h {
                                glViewport(0, 0, surf_w, surf_h);
                                glClearColor(0.0, 0.0, 0.0, 1.0);
                                glClear(GL_COLOR_BUFFER_BIT);
                            }
                            glViewport(dst_x, surf_h - dst_y_top - dst_h, dst_w, dst_h);

                            glActiveTexture(GL_TEXTURE0);
                            glBindTexture(GL_TEXTURE_EXTERNAL_OES, self.ext_tex);
                            bind_img(GL_TEXTURE_EXTERNAL_OES, img);

                            glUseProgram(self.ext_prog);
                            glUniform1i(self.ext_u_tex, 0);
                            glUniform1i(self.ext_u_swizzle, swizzle);
                            glDrawArrays(GL_TRIANGLES, 0, 3);
                            self.draw_overlays(
                                overlays,
                                surf_w,
                                surf_h,
                                dst_x,
                                dst_y_top,
                                dst_w,
                                dst_h,
                                info.width,
                                info.height,
                            );
                            if eglSwapBuffers(self.display, self.surface) != EGL_FALSE {
                                return true;
                            }
                        }
                    }
                }
            }

            // Persistent zero-mmap-churn linear DMA-BUF path (maps each swapchain buffer ONCE
            // and reuses the mapping with DMA_BUF_IOCTL_SYNC + partial damage upload).
            let total_len = (info.offset as usize)
                .saturating_add((info.height as usize).saturating_mul(info.stride as usize));
            if total_len == 0 {
                return false;
            }
            const DMA_BUF_IOCTL_SYNC: libc::c_ulong = 0x4008_6200;
            const DMA_BUF_SYNC_READ: u64 = 1 << 0;
            const DMA_BUF_SYNC_START: u64 = 0 << 2;
            const DMA_BUF_SYNC_END: u64 = 1 << 2;

            let ptr = match self.dmabuf_map_cache.get(&info.buffer_key) {
                Some(entry) if entry.len >= total_len => entry.ptr,
                _ => {
                    if let Some(old) = self.dmabuf_map_cache.remove(&info.buffer_key) {
                        unsafe {
                            libc::munmap(old.ptr, old.len);
                        }
                    }
                    if self.dmabuf_map_cache.len() >= 32 {
                        for (_, old) in self.dmabuf_map_cache.drain() {
                            unsafe {
                                libc::munmap(old.ptr, old.len);
                            }
                        }
                    }
                    let mapped = unsafe {
                        libc::mmap(
                            std::ptr::null_mut(),
                            total_len,
                            libc::PROT_READ,
                            libc::MAP_SHARED,
                            info.fd,
                            0,
                        )
                    };
                    if mapped == libc::MAP_FAILED {
                        let err = std::io::Error::last_os_error();
                        egl_log(&format!(
                            "dmabuf mmap FAILED fd={} len={} {}x{} stride={} fmt=0x{:08x} mod=0x{:x} err={}",
                            info.fd, total_len, info.width, info.height, info.stride, info.drm_format, info.modifier, err
                        ));
                        return false;
                    }
                    self.dmabuf_map_cache.insert(
                        info.buffer_key,
                        MappedDmabuf {
                            ptr: mapped,
                            len: total_len,
                        },
                    );
                    mapped
                }
            };

            let mut sync_start: u64 = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
            unsafe {
                libc::ioctl(info.fd, DMA_BUF_IOCTL_SYNC as _, &mut sync_start as *mut u64);
            }
            let fmt = match info.drm_format {
                DRM_FORMAT_ARGB8888 => ShmPixelFormat::Argb8888,
                DRM_FORMAT_XRGB8888 => ShmPixelFormat::Xrgb8888,
                DRM_FORMAT_ABGR8888 => ShmPixelFormat::Abgr8888,
                DRM_FORMAT_XBGR8888 => ShmPixelFormat::Xbgr8888,
                _ => ShmPixelFormat::Argb8888,
            };
            let slice = unsafe {
                std::slice::from_raw_parts(
                    (ptr as *const u8).add(info.offset as usize),
                    total_len - info.offset as usize,
                )
            };
            let ok = self.present_shm(
                slice,
                info.width,
                info.height,
                info.stride as i32,
                fmt,
                damage,
                false,
                overlays,
            );
            let mut sync_end: u64 = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
            unsafe {
                libc::ioctl(info.fd, DMA_BUF_IOCTL_SYNC as _, &mut sync_end as *mut u64);
            }
            ok
        }

        unsafe fn make_current(&self) -> bool {
            let key = (self.surface as usize, self.context as usize);
            if CURRENT_EGL.with(|c| c.get() == key) {
                return true;
            }
            if eglMakeCurrent(self.display, self.surface, self.surface, self.context) == EGL_FALSE {
                CURRENT_EGL.with(|c| c.set((0, 0)));
                return false;
            }
            CURRENT_EGL.with(|c| c.set(key));
            true
        }

        unsafe fn surface_size(&self, fallback_w: i32, fallback_h: i32) -> (i32, i32) {
            let mut w = 0;
            let mut h = 0;
            eglQuerySurface(self.display, self.surface, EGL_WIDTH, &mut w);
            eglQuerySurface(self.display, self.surface, EGL_HEIGHT, &mut h);
            if w > 0 && h > 0 {
                (w, h)
            } else {
                (fallback_w, fallback_h)
            }
        }
    }

    impl Drop for EglPresenter {
        fn drop(&mut self) {
            unsafe {
                self.clear_image_cache();
                for (_, mapped) in self.dmabuf_map_cache.drain() {
                    libc::munmap(mapped.ptr, mapped.len);
                }
                let _ = eglMakeCurrent(self.display, self.surface, self.surface, self.context);
                for (_, entry) in self.overlay_tex_cache.drain() {
                    glDeleteTextures(1, &entry.tex);
                }
                let texs = [self.shm_tex[0], self.shm_tex[1], self.ext_tex, self.popup_tex];
                glDeleteTextures(4, texs.as_ptr());
                if self.shm_prog != 0 {
                    glDeleteProgram(self.shm_prog);
                }
                if self.ext_prog != 0 {
                    glDeleteProgram(self.ext_prog);
                }
                let _ = eglMakeCurrent(
                    self.display,
                    EGL_NO_SURFACE,
                    EGL_NO_SURFACE,
                    EGL_NO_CONTEXT,
                );
                CURRENT_EGL.with(|c| c.set((0, 0)));
                let _ = eglDestroySurface(self.display, self.surface);
                let _ = eglDestroyContext(self.display, self.context);
            }
        }
    }

    fn drm_to_swizzle(drm_format: u32) -> i32 {
        match drm_format {
            DRM_FORMAT_ARGB8888 => 1,
            DRM_FORMAT_XRGB8888 => 2,
            DRM_FORMAT_XBGR8888 => 3,
            _ => 0,
        }
    }

    unsafe fn compile_shader(ty: c_uint, src: &[u8]) -> c_uint {
        let shader = glCreateShader(ty);
        let ptr = src.as_ptr() as *const c_char;
        glShaderSource(shader, 1, &ptr, std::ptr::null());
        glCompileShader(shader);
        let mut ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &mut ok);
        if ok == 0 {
            glDeleteShader(shader);
            return 0;
        }
        shader
    }

    unsafe fn build_program(vs_src: &[u8], fs_src: &[u8]) -> c_uint {
        let vs = compile_shader(GL_VERTEX_SHADER, vs_src);
        let fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
        if vs == 0 || fs == 0 {
            if vs != 0 {
                glDeleteShader(vs);
            }
            if fs != 0 {
                glDeleteShader(fs);
            }
            return 0;
        }
        let prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        let mut ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &mut ok);
        if ok == 0 {
            glDeleteProgram(prog);
            return 0;
        }
        prog
    }
}

#[cfg(not(target_os = "android"))]
mod imp {
    use super::*;

    pub struct EglPresenter;

    impl EglPresenter {
        pub unsafe fn new(_native_window: *mut c_void) -> Option<Self> {
            None
        }

        pub fn evict_buffer(&mut self, _buffer_key: u64) {}

        pub fn evict_overlay_surface(&mut self, _surface_key: u64) {}

        pub fn present_shm(
            &mut self,
            _src: &[u8],
            _width: i32,
            _height: i32,
            _stride: i32,
            _format: ShmPixelFormat,
            _damage: Option<DamageRect>,
            _overlays: &[PopupOverlay<'_>],
        ) -> bool {
            true
        }

        pub fn present_ahb(
            &mut self,
            _ahb: &Arc<AhbBuffer>,
            _token_id: u64,
            _flip_y: bool,
            _opaque: bool,
            _overlays: &[PopupOverlay<'_>],
        ) -> bool {
            false
        }

        pub fn present_dmabuf(
            &mut self,
            _info: &DmabufPresentInfo,
            _damage: Option<DamageRect>,
            _overlays: &[PopupOverlay<'_>],
        ) -> bool {
            true
        }
    }
}

pub use imp::EglPresenter;
