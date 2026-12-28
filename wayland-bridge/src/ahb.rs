use std::collections::HashMap;
use std::ffi::c_void;
use std::io;
#[cfg(target_os = "android")]
use std::os::fd::FromRawFd;
use std::os::fd::{OwnedFd, RawFd};
use std::path::Path;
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
        fn AHardwareBuffer_recvHandleFromUnixSocket(
            socket_fd: c_int,
            out_buffer: *mut *mut AHardwareBuffer,
        ) -> c_int;
    }

    pub struct AhbBuffer {
        ptr: *mut AHardwareBuffer,
        pub width: i32,
        pub height: i32,
        pub stride_bytes: u32,
        dmabuf_fd: RawFd,
        inode_key: Option<(u64, u64)>,
        latest_fence: Mutex<Option<OwnedFd>>,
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
                inode_key: Some(inode_key),
                latest_fence: Mutex::new(None),
            });
            register_weak(inode_key, &arc);
            Some(arc)
        }

        /// Wrap an `AHardwareBuffer*` received from `libvirgl_server.so` over `lar-ahb.sock`.
        pub fn from_received(
            raw: *mut AHardwareBuffer,
            width: i32,
            height: i32,
        ) -> Option<Arc<Self>> {
            if raw.is_null() || width <= 0 || height <= 0 {
                if !raw.is_null() {
                    unsafe { AHardwareBuffer_release(raw) };
                }
                return None;
            }
            let mut actual = AHardwareBufferDesc::default();
            unsafe {
                AHardwareBuffer_describe(raw, &mut actual);
            }
            let stride_px = actual.stride.max(width as u32);
            let stride_bytes = stride_px.saturating_mul(4);
            let handle = unsafe { AHardwareBuffer_getNativeHandle(raw) };
            let fd = if !handle.is_null() {
                let num_fds = unsafe { (*handle).num_fds };
                if num_fds > 0 {
                    unsafe { (*handle).data[0] }
                } else {
                    -1
                }
            } else {
                -1
            };
            let inode_key = if fd >= 0 { fd_inode_key(fd) } else { None };
            let arc = Arc::new(Self {
                ptr: raw,
                width,
                height,
                stride_bytes,
                dmabuf_fd: fd,
                inode_key,
                latest_fence: Mutex::new(None),
            });
            if let Some(key) = inode_key {
                register_weak(key, &arc);
            }
            Some(arc)
        }

        pub fn recv_from_socket(sock_fd: RawFd, width: i32, height: i32) -> Option<Arc<Self>> {
            let mut raw: *mut AHardwareBuffer = std::ptr::null_mut();
            let rc = unsafe { AHardwareBuffer_recvHandleFromUnixSocket(sock_fd, &mut raw) };
            if rc != 0 || raw.is_null() {
                return None;
            }
            Self::from_received(raw, width, height)
        }

        pub fn set_fence(&self, fence: Option<OwnedFd>) {
            if let Ok(mut guard) = self.latest_fence.lock() {
                *guard = fence;
            }
        }

        pub fn take_fence(&self) -> Option<OwnedFd> {
            self.latest_fence.lock().ok().and_then(|mut g| g.take())
        }

        pub fn as_ptr(&self) -> *mut c_void {
            self.ptr as *mut c_void
        }

        pub fn dup_dmabuf_fd(&self) -> io::Result<OwnedFd> {
            if self.dmabuf_fd < 0 {
                return Err(io::Error::from_raw_os_error(libc::EBADF));
            }
            let dup_fd = unsafe { libc::fcntl(self.dmabuf_fd, libc::F_DUPFD_CLOEXEC, 0) };
            if dup_fd < 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(unsafe { OwnedFd::from_raw_fd(dup_fd) })
        }
    }

    impl Drop for AhbBuffer {
        fn drop(&mut self) {
            if let Some(key) = self.inode_key {
                unregister_key(key);
            }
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

        pub fn recv_from_socket(_sock_fd: RawFd, _width: i32, _height: i32) -> Option<Arc<Self>> {
            None
        }

        pub fn set_fence(&self, _fence: Option<OwnedFd>) {}

        pub fn take_fence(&self) -> Option<OwnedFd> {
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
static TOKEN_REGISTRY: OnceLock<Mutex<HashMap<u64, Arc<AhbBuffer>>>> = OnceLock::new();
static SIDEBAND_STARTED: OnceLock<()> = OnceLock::new();

fn registry() -> &'static Mutex<HashMap<(u64, u64), Weak<AhbBuffer>>> {
    AHB_REGISTRY.get_or_init(|| Mutex::new(HashMap::new()))
}

fn token_registry() -> &'static Mutex<HashMap<u64, Arc<AhbBuffer>>> {
    TOKEN_REGISTRY.get_or_init(|| Mutex::new(HashMap::new()))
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

/// Look up a zero-copy `AhbBuffer` registered by `libvirgl_server.so` over `lar-ahb.sock`.
pub fn lookup_ahb_by_token(token_id: u64) -> Option<Arc<AhbBuffer>> {
    token_registry().lock().ok()?.get(&token_id).cloned()
}

/// Starts the trusted in-app Unix socket listener (`lar-ahb.sock`) that receives zero-copy
/// `AHardwareBuffer` handles and native GPU sync fences from `libvirgl_server.so`.
#[cfg(target_os = "android")]
pub fn ensure_ahb_sideband_server(socket_path: &Path) {
    use std::os::fd::AsRawFd;
    use std::os::unix::net::{UnixListener, UnixStream};

    let path = socket_path.to_path_buf();
    SIDEBAND_STARTED.get_or_init(move || {
        let _ = std::fs::remove_file(&path);
        let listener = match UnixListener::bind(&path) {
            Ok(l) => l,
            Err(_) => return,
        };
        let _ = std::thread::Builder::new()
            .name("lar-ahb-sideband".to_string())
            .spawn(move || {
                for incoming in listener.incoming() {
                    let Ok(stream) = incoming else { continue };
                    let _ = std::thread::Builder::new()
                        .name("lar-ahb-client".to_string())
                        .spawn(move || handle_ahb_client(stream));
                }
            });
    });

    fn recv_msg_32(fd: RawFd) -> Option<([u8; 32], Option<OwnedFd>)> {
        let mut buf = [0u8; 32];
        let mut got = 0usize;
        let mut received_fd: Option<OwnedFd> = None;
        while got < 32 {
            let mut iov = libc::iovec {
                iov_base: buf[got..].as_mut_ptr() as *mut c_void,
                iov_len: 32 - got,
            };
            let mut cmsg_buf = [0u64; 8];
            let mut mh: libc::msghdr = unsafe { std::mem::zeroed() };
            mh.msg_iov = &mut iov;
            mh.msg_iovlen = 1;
            mh.msg_control = cmsg_buf.as_mut_ptr() as *mut c_void;
            mh.msg_controllen = std::mem::size_of_val(&cmsg_buf) as _;

            let n = unsafe { libc::recvmsg(fd, &mut mh, libc::MSG_CMSG_CLOEXEC) };
            if n < 0 {
                let err = io::Error::last_os_error();
                if err.kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return None;
            }
            if n == 0 {
                return None;
            }
            got += n as usize;

            unsafe {
                let mut cm = libc::CMSG_FIRSTHDR(&mh);
                while !cm.is_null() {
                    if (*cm).cmsg_level == libc::SOL_SOCKET && (*cm).cmsg_type == libc::SCM_RIGHTS {
                        let data_ptr = libc::CMSG_DATA(cm) as *const libc::c_int;
                        let data_len = (*cm).cmsg_len as usize - libc::CMSG_LEN(0) as usize;
                        let count = data_len / std::mem::size_of::<libc::c_int>();
                        for i in 0..count {
                            let raw_fd = std::ptr::read_unaligned(data_ptr.add(i));
                            if raw_fd >= 0 {
                                let owned = OwnedFd::from_raw_fd(raw_fd);
                                if received_fd.is_none() {
                                    received_fd = Some(owned);
                                }
                            }
                        }
                    }
                    cm = libc::CMSG_NXTHDR(&mh, cm);
                }
            }
        }
        Some((buf, received_fd))
    }

    fn send_ack(fd: RawFd, byte: u8) -> bool {
        let mut b = [byte];
        loop {
            let n = unsafe { libc::send(fd, b.as_mut_ptr() as *const c_void, 1, libc::MSG_NOSIGNAL) };
            if n < 0 {
                if io::Error::last_os_error().kind() == io::ErrorKind::Interrupted {
                    continue;
                }
                return false;
            }
            return n == 1;
        }
    }

    fn handle_ahb_client(stream: UnixStream) {
        let fd = stream.as_raw_fd();
        let mut owned_tokens: Vec<u64> = Vec::new();
        const OP_REGISTER: u32 = 1;
        const OP_UNREGISTER: u32 = 2;
        const OP_SET_FENCE: u32 = 3;

        while let Some((hdr, fence_fd)) = recv_msg_32(fd) {
            let op = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
            let _flags = u32::from_le_bytes(hdr[4..8].try_into().unwrap());
            let token_id = u64::from_le_bytes(hdr[8..16].try_into().unwrap());
            let width = u32::from_le_bytes(hdr[16..20].try_into().unwrap()) as i32;
            let height = u32::from_le_bytes(hdr[20..24].try_into().unwrap()) as i32;
            let _gen = u64::from_le_bytes(hdr[24..32].try_into().unwrap());

            match op {
                OP_REGISTER => {
                    if let Some(ahb) = AhbBuffer::recv_from_socket(fd, width, height) {
                        if let Ok(mut map) = token_registry().lock() {
                            map.insert(token_id, ahb);
                        }
                        owned_tokens.push(token_id);
                        if !send_ack(fd, 1) {
                            break;
                        }
                    } else {
                        let _ = send_ack(fd, 0);
                        break;
                    }
                }
                OP_UNREGISTER => {
                    if let Ok(mut map) = token_registry().lock() {
                        map.remove(&token_id);
                    }
                    owned_tokens.retain(|&t| t != token_id);
                    if !send_ack(fd, 1) {
                        break;
                    }
                }
                OP_SET_FENCE => {
                    if let Some(ahb) = lookup_ahb_by_token(token_id) {
                        ahb.set_fence(fence_fd);
                    }
                }
                _ => break,
            }
        }

        if !owned_tokens.is_empty() {
            if let Ok(mut map) = token_registry().lock() {
                for tok in owned_tokens {
                    map.remove(&tok);
                }
            }
        }
    }
}

#[cfg(not(target_os = "android"))]
pub fn ensure_ahb_sideband_server(_socket_path: &Path) {}
