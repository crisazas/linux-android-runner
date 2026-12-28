use std::ffi::c_void;

use crate::egl_presenter::{DamageRect, DmabufPresentInfo, PopupOverlay};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ShmPixelFormat {
    Argb8888,
    Xrgb8888,
    Abgr8888,
    Xbgr8888,
}

#[cfg(target_os = "android")]
mod imp {
    use super::*;
    use crate::egl_presenter::EglPresenter;
    use std::ptr::NonNull;
    use std::sync::atomic::{AtomicI32, Ordering};
    use std::sync::Mutex;

    pub const WINDOW_FORMAT_RGBA_8888: i32 = 1;

    #[repr(C)]
    pub struct ANativeWindow {
        _private: [u8; 0],
    }

    #[repr(C)]
    pub struct ANativeWindowBuffer {
        pub width: i32,
        pub height: i32,
        pub stride: i32,
        pub format: i32,
        pub bits: *mut c_void,
        pub reserved: [u32; 6],
    }

    #[link(name = "android")]
    extern "C" {
        fn ANativeWindow_fromSurface(env: *mut c_void, surface: *mut c_void) -> *mut ANativeWindow;
        fn ANativeWindow_release(window: *mut ANativeWindow);
        fn ANativeWindow_setBuffersGeometry(
            window: *mut ANativeWindow,
            width: i32,
            height: i32,
            format: i32,
        ) -> i32;
        fn ANativeWindow_lock(
            window: *mut ANativeWindow,
            out_buffer: *mut ANativeWindowBuffer,
            in_out_dirty_bounds: *mut c_void,
        ) -> i32;
        fn ANativeWindow_unlockAndPost(window: *mut ANativeWindow) -> i32;
    }

    enum PresenterState {
        Uninitialized,
        Egl(EglPresenter),
        CpuFallback,
    }

    pub struct NativeWindow {
        ptr: NonNull<ANativeWindow>,
        geom_w: AtomicI32,
        geom_h: AtomicI32,
        presenter: Mutex<PresenterState>,
    }

    // SAFETY: ANativeWindow is reference-counted and presentation is serialized on the
    // compositor thread (and protected by `presenter` Mutex).
    unsafe impl Send for NativeWindow {}

    impl NativeWindow {
        /// Acquire an `ANativeWindow` reference from a JNI `android.view.Surface`.
        ///
        /// # Safety
        /// `env` must be a valid `JNIEnv*` and `surface` a valid `jobject` of `android.view.Surface`.
        pub unsafe fn from_surface(env: *mut c_void, surface: *mut c_void) -> Option<Self> {
            let raw = ANativeWindow_fromSurface(env, surface);
            NonNull::new(raw).map(|ptr| Self {
                ptr,
                geom_w: AtomicI32::new(0),
                geom_h: AtomicI32::new(0),
                presenter: Mutex::new(PresenterState::Uninitialized),
            })
        }

        fn ensure_presenter(&self, guard: &mut PresenterState) {
            if matches!(guard, PresenterState::Uninitialized) {
                match unsafe { EglPresenter::new(self.ptr.as_ptr() as *mut c_void) } {
                    Some(egl) => *guard = PresenterState::Egl(egl),
                    None => *guard = PresenterState::CpuFallback,
                }
            }
        }

        pub fn evict_buffer(&self, buffer_key: u64) {
            if let Ok(mut guard) = self.presenter.lock() {
                if let PresenterState::Egl(egl) = &mut *guard {
                    egl.evict_buffer(buffer_key);
                }
            }
        }

        pub fn evict_overlay_surface(&self, surface_key: u64) {
            if let Ok(mut guard) = self.presenter.lock() {
                if let PresenterState::Egl(egl) = &mut *guard {
                    egl.evict_overlay_surface(surface_key);
                }
            }
        }

        pub fn present_ahb_buffer(
            &self,
            ahb: &std::sync::Arc<crate::ahb::AhbBuffer>,
            token_id: u64,
            flip_y: bool,
            opaque: bool,
            overlays: &[PopupOverlay<'_>],
        ) -> bool {
            let Ok(mut guard) = self.presenter.lock() else {
                return false;
            };
            self.ensure_presenter(&mut guard);
            match &mut *guard {
                PresenterState::Egl(egl) => {
                    egl.present_ahb(ahb, token_id, flip_y, opaque, overlays)
                }
                _ => false,
            }
        }

        pub fn present_dmabuf_buffer(
            &self,
            info: &DmabufPresentInfo,
            damage: Option<DamageRect>,
            overlays: &[PopupOverlay<'_>],
        ) -> bool {
            let Ok(mut guard) = self.presenter.lock() else {
                return false;
            };
            self.ensure_presenter(&mut guard);
            match &mut *guard {
                PresenterState::Egl(egl) => egl.present_dmabuf(info, damage, overlays),
                _ => false,
            }
        }

        #[allow(clippy::too_many_arguments)]
        pub fn present_shm_buffer(
            &self,
            src: &[u8],
            width: i32,
            height: i32,
            stride: i32,
            format: ShmPixelFormat,
            damage: Option<DamageRect>,
            flip_y: bool,
            overlays: &[PopupOverlay<'_>],
        ) -> bool {
            let Ok(mut guard) = self.presenter.lock() else {
                return false;
            };
            self.ensure_presenter(&mut guard);
            match &mut *guard {
                PresenterState::Egl(egl) => {
                    egl.present_shm(src, width, height, stride, format, damage, flip_y, overlays)
                }
                PresenterState::CpuFallback => {
                    self.present_shm_cpu(src, width, height, stride, format)
                }
                PresenterState::Uninitialized => false,
            }
        }

        fn present_shm_cpu(
            &self,
            src: &[u8],
            width: i32,
            height: i32,
            stride: i32,
            format: ShmPixelFormat,
        ) -> bool {
            if width <= 0 || height <= 0 || stride < width * 4 {
                return false;
            }
            let needed = (height as usize).saturating_mul(stride as usize);
            if src.len() < needed {
                return false;
            }

            if self.geom_w.load(Ordering::Relaxed) != width
                || self.geom_h.load(Ordering::Relaxed) != height
            {
                let rc = unsafe {
                    ANativeWindow_setBuffersGeometry(
                        self.ptr.as_ptr(),
                        width,
                        height,
                        WINDOW_FORMAT_RGBA_8888,
                    )
                };
                if rc != 0 {
                    return false;
                }
                self.geom_w.store(width, Ordering::Relaxed);
                self.geom_h.store(height, Ordering::Relaxed);
            }

            let mut out = ANativeWindowBuffer {
                width: 0,
                height: 0,
                stride: 0,
                format: 0,
                bits: std::ptr::null_mut(),
                reserved: [0; 6],
            };

            let lock_rc = unsafe {
                ANativeWindow_lock(self.ptr.as_ptr(), &mut out, std::ptr::null_mut())
            };
            if lock_rc != 0 || out.bits.is_null() {
                return false;
            }

            let copy_w = width.min(out.width) as usize;
            let copy_h = height.min(out.height) as usize;
            let dst_stride_bytes = (out.stride as usize) * 4;
            let src_stride_bytes = stride as usize;
            let dst_base = out.bits as *mut u8;

            for y in 0..copy_h {
                let src_row = &src[y * src_stride_bytes..y * src_stride_bytes + copy_w * 4];
                let dst_row = unsafe {
                    std::slice::from_raw_parts_mut(dst_base.add(y * dst_stride_bytes), copy_w * 4)
                };

                match format {
                    ShmPixelFormat::Argb8888 => {
                        for (s, d) in src_row.chunks_exact(4).zip(dst_row.chunks_exact_mut(4)) {
                            d[0] = s[2];
                            d[1] = s[1];
                            d[2] = s[0];
                            d[3] = s[3];
                        }
                    }
                    ShmPixelFormat::Xrgb8888 => {
                        for (s, d) in src_row.chunks_exact(4).zip(dst_row.chunks_exact_mut(4)) {
                            d[0] = s[2];
                            d[1] = s[1];
                            d[2] = s[0];
                            d[3] = 0xff;
                        }
                    }
                    ShmPixelFormat::Abgr8888 => {
                        dst_row.copy_from_slice(src_row);
                    }
                    ShmPixelFormat::Xbgr8888 => {
                        for (s, d) in src_row.chunks_exact(4).zip(dst_row.chunks_exact_mut(4)) {
                            d[0] = s[0];
                            d[1] = s[1];
                            d[2] = s[2];
                            d[3] = 0xff;
                        }
                    }
                }
            }

            unsafe {
                ANativeWindow_unlockAndPost(self.ptr.as_ptr());
            }
            true
        }
    }

    impl Drop for NativeWindow {
        fn drop(&mut self) {
            // Destroy EGL surface/context BEFORE releasing ANativeWindow.
            if let Ok(mut guard) = self.presenter.lock() {
                *guard = PresenterState::CpuFallback;
            }
            unsafe {
                ANativeWindow_release(self.ptr.as_ptr());
            }
        }
    }
}

#[cfg(not(target_os = "android"))]
mod imp {
    use super::*;

    pub struct NativeWindow;

    impl NativeWindow {
        pub unsafe fn from_surface(_env: *mut c_void, _surface: *mut c_void) -> Option<Self> {
            Some(Self)
        }

        pub fn evict_buffer(&self, _buffer_key: u64) {}

        pub fn evict_overlay_surface(&self, _surface_key: u64) {}

        #[allow(clippy::too_many_arguments)]
        pub fn present_shm_buffer(
            &self,
            _src: &[u8],
            _width: i32,
            _height: i32,
            _stride: i32,
            _format: ShmPixelFormat,
            _damage: Option<DamageRect>,
            _flip_y: bool,
            _overlays: &[PopupOverlay<'_>],
        ) -> bool {
            true
        }

        pub fn present_ahb_buffer(
            &self,
            _ahb: &std::sync::Arc<crate::ahb::AhbBuffer>,
            _token_id: u64,
            _flip_y: bool,
            _opaque: bool,
            _overlays: &[PopupOverlay<'_>],
        ) -> bool {
            false
        }

        pub fn present_dmabuf_buffer(
            &self,
            _info: &DmabufPresentInfo,
            _damage: Option<DamageRect>,
            _overlays: &[PopupOverlay<'_>],
        ) -> bool {
            true
        }
    }
}

pub use imp::NativeWindow;
