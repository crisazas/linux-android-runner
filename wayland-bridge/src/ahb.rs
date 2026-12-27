use std::collections::HashMap;
use std::ffi::c_void;
use std::io;
#[cfg(target_os = "android")]
use std::os::fd::FromRawFd;
use std::os::fd::{OwnedFd, RawFd};
use std::sync::{Arc, Mutex, OnceLock, Weak};

#[cfg(target_os = "android")]
mod imp {
    use super::*;
    use std::ffi::c_int;

    #[repr(C)]
    pub struct AHardwareBuffer {
        _private: [u8; 0],
    }

    #[repr(C)]
    #[derive(Clone, Copy, Default)]
    pub struct AHardwareBufferDesc {
        pub width: u32,
        pub height: u32,
        pub layers: u32,
        pub format: u32,
        pub usage: u64,
        pub stride: u32,
        pub rfu0: u32,
        pub rfu1: u64,
    }

    #[repr(C)]
    struct NativeHandle {
        version: c_int,
        num_fds: c_int,
        num_ints: c_int,
        // Flexible array member: data[0..num_fds] are file descriptors.
        data: [c_int; 1],
    }

    // Android NDK AHardwareBuffer format & usage flags
    const AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM: u32 = 1;
    const AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN: u64 = 3;
    const AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN: u64 = 3 << 4;
    const AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE: u64 = 1 << 8;

    #[link(name = "android")]
    extern "C" {
        fn AHardwareBuffer_allocate(
            desc: *const AHardwareBufferDesc,
            out_buffer: *mut *mut AHardwareBuffer,
        ) -> c_int;
        fn AHardwareBuffer_describe(
            buffer: *const AHardwareBuffer,
            out_desc: *mut AHardwareBufferDesc,
        );
        fn AHardwareBuffer_release(buffer: *mut AHardwareBuffer);
        fn AHardwareBuffer_getNativeHandle(buffer: *const AHardwareBuffer) -> *const NativeHandle;
    }

    pub struct AhbBuffer {
        ptr: *mut AHardwareBuffer,
        pub width: i32,
        pub height: i32,
        pub stride_bytes: u32,
        dmabuf_fd: RawFd,
        inode_key: (u64, u64),
    }

    // SAFETY: AHardwareBuffer is thread-safe and reference-counted by Android's GraphicBuffer.
    unsafe impl Send for AhbBuffer {}
    unsafe impl Sync for AhbBuffer {}

    impl AhbBuffer {
        /// Allocate a linear, GPU-sampleable, CPU-mappable `AHardwareBuffer` backed by a
        /// genuine Gralloc `dma_buf` FD so `EglPresenter` can sample it zero-copy via
        /// `EGL_NATIVE_BUFFER_ANDROID` (`EGLImageKHR` -> `GL_TEXTURE_EXTERNAL_OES`).
        pub fn allocate(width: i32, height: i32) -> Option<Arc<Self>> {
            if width <= 0 || height <= 0 {
                return None;
            }
            let desc = AHardwareBufferDesc {
                width: width as u32,
                height: height as u32,
                layers: 1,
                format: AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
                usage: AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE
                    | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN
                    | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
                stride: 0,
                rfu0: 0,
                rfu1: 0,
            };

            let mut raw: *mut AHardwareBuffer = std::ptr::null_mut();
            let rc = unsafe { AHardwareBuffer_allocate(&desc, &mut raw) };
            if rc != 0 || raw.is_null() {
                return None;
            }

            let mut actual = AHardwareBufferDesc::default();
            unsafe {
                AHardwareBuffer_describe(raw, &mut actual);
            }
            let stride_px = actual.stride.max(width as u32);
            let stride_bytes = stride_px.saturating_mul(4);

            let handle = unsafe { AHardwareBuffer_getNativeHandle(raw) };
            if handle.is_null() {
                unsafe { AHardwareBuffer_release(raw) };
                return None;
            }
            let (num_fds, fd) = unsafe { ((*handle).num_fds, (*handle).data[0]) };
            if num_fds < 1 || fd < 0 {
                unsafe { AHardwareBuffer_release(raw) };
                return None;
            }

            let Some(inode_key) = fd_inode_key(fd) else {
                unsafe { AHardwareBuffer_release(raw) };
                return None;
            };

            let arc = Arc::new(Self {
                ptr: raw,
                width,
                height,
                stride_bytes,
                dmabuf_fd: fd,
                inode_key,
            });
            register_weak(inode_key, &arc);
            Some(arc)
        }

        pub fn as_ptr(&self) -> *mut c_void {
            self.ptr as *mut c_void
        }

        pub fn dup_dmabuf_fd(&self) -> io::Result<OwnedFd> {
            let dup_fd = unsafe { libc::fcntl(self.dmabuf_fd, libc::F_DUPFD_CLOEXEC, 0) };
            if dup_fd < 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(unsafe { OwnedFd::from_raw_fd(dup_fd) })
        }
    }

    impl Drop for AhbBuffer {
        fn drop(&mut self) {
            unregister_key(self.inode_key);
            unsafe {
                AHardwareBuffer_release(self.ptr);
            }
        }
    }
}

#[cfg(not(target_os = "android"))]
mod imp {
    use super::*;

    pub struct AhbBuffer {
        pub width: i32,
        pub height: i32,
        pub stride_bytes: u32,
    }

    impl AhbBuffer {
        pub fn allocate(_width: i32, _height: i32) -> Option<Arc<Self>> {
            None
        }

        pub fn as_ptr(&self) -> *mut c_void {
            std::ptr::null_mut()
        }

        pub fn dup_dmabuf_fd(&self) -> io::Result<OwnedFd> {
            Err(io::Error::from_raw_os_error(libc::ENOSYS))
        }
    }
}

pub use imp::AhbBuffer;

static AHB_REGISTRY: OnceLock<Mutex<HashMap<(u64, u64), Weak<AhbBuffer>>>> = OnceLock::new();

fn registry() -> &'static Mutex<HashMap<(u64, u64), Weak<AhbBuffer>>> {
    AHB_REGISTRY.get_or_init(|| Mutex::new(HashMap::new()))
}

pub fn fd_inode_key(fd: RawFd) -> Option<(u64, u64)> {
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::fstat(fd, &mut st) } != 0 {
        return None;
    }
    Some((st.st_dev as u64, st.st_ino as u64))
}

#[allow(dead_code)]
fn register_weak(key: (u64, u64), ahb: &Arc<AhbBuffer>) {
    if let Ok(mut map) = registry().lock() {
        map.insert(key, Arc::downgrade(ahb));
    }
}

#[allow(dead_code)]
fn unregister_key(key: (u64, u64)) {
    if let Ok(mut map) = registry().lock() {
        map.remove(&key);
    }
}

/// Look up an active app-owned `AhbBuffer` matching a `dma_buf` FD received over `AF_UNIX`.
pub fn lookup_ahb_by_fd(fd: RawFd) -> Option<Arc<AhbBuffer>> {
    let key = fd_inode_key(fd)?;
    let mut map = registry().lock().ok()?;
    match map.get(&key).and_then(|w| w.upgrade()) {
        Some(arc) => Some(arc),
        None => {
            map.remove(&key);
            None
        }
    }
}
