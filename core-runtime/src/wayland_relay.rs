use std::collections::{HashMap, HashSet, VecDeque};
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Duration;

const TAG_WAYLAND: u8 = 0x00;
const TAG_CREATE_POOL: u8 = 0x01;
const TAG_RESIZE_POOL: u8 = 0x02;
const TAG_OFFER_RECEIVE: u8 = 0x03;
const TAG_CREATE_DMABUF: u8 = 0x04;

// Linux dma-buf cache sync ioctl (linux/dma-buf.h)
const DMA_BUF_IOCTL_SYNC: libc::Ioctl = 0x4008_6200u32 as libc::Ioctl;
const DMA_BUF_SYNC_READ: u64 = 1 << 0;
const DMA_BUF_SYNC_WRITE: u64 = 1 << 1;
const DMA_BUF_SYNC_START: u64 = 0 << 2;
const DMA_BUF_SYNC_END: u64 = 1 << 2;

/// Pre-bound listener created before `fork()` so the root guest can connect immediately
/// without any startup race, then served on a background thread in the parent process.
pub struct BoundWaylandProxy {
    listener: UnixListener,
    proxy_socket_path: PathBuf,
    bridge_socket_path: PathBuf,
    display_name: String,
}

pub struct WaylandProxyHandle {
    stop: Arc<AtomicBool>,
    proxy_socket_path: PathBuf,
    thread: Option<JoinHandle<()>>,
}

impl BoundWaylandProxy {
    pub fn bind_if_available(host_run_dir: &Path) -> Option<Self> {
        let bridge_socket_path = host_run_dir.join("wayland-root-bridge");
        if !bridge_socket_path.exists() {
            return None;
        }
        let display_name = format!("wayland-root-{}", std::process::id());
        let proxy_socket_path = host_run_dir.join(&display_name);
        let _ = std::fs::remove_file(&proxy_socket_path);

        let listener = UnixListener::bind(&proxy_socket_path).ok()?;
        let _ = listener.set_nonblocking(true);
        if let Ok(c_path) = std::ffi::CString::new(proxy_socket_path.to_string_lossy().as_bytes()) {
            unsafe {
                libc::chmod(c_path.as_ptr(), 0o666);
            }
        }

        Some(Self {
            listener,
            proxy_socket_path,
            bridge_socket_path,
            display_name,
        })
    }

    pub fn display_name(&self) -> &str {
        &self.display_name
    }

    pub fn spawn(self) -> WaylandProxyHandle {
        let stop = Arc::new(AtomicBool::new(false));
        let stop_clone = Arc::clone(&stop);
        let listener = self.listener;
        let bridge_path = self.bridge_socket_path;
        let sock_path = self.proxy_socket_path.clone();

        let thread = thread::Builder::new()
            .name("lar-root-wl-proxy".to_string())
            .spawn(move || {
                while !stop_clone.load(Ordering::Relaxed) {
                    match listener.accept() {
                        Ok((guest, _)) => {
                            let bp = bridge_path.clone();
                            let _ = thread::Builder::new()
                                .name("lar-root-wl-conn".to_string())
                                .spawn(move || {
                                    let _ = serve_guest_client(guest, &bp);
                                });
                        }
                        Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                            thread::sleep(Duration::from_millis(10));
                        }
                        Err(_) => break,
                    }
                }
                let _ = std::fs::remove_file(&sock_path);
            })
            .ok();

        WaylandProxyHandle {
            stop,
            proxy_socket_path: self.proxy_socket_path,
            thread,
        }
    }
}

impl WaylandProxyHandle {
    pub fn shutdown(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(h) = self.thread.take() {
            let _ = h.join();
        }
        let _ = std::fs::remove_file(&self.proxy_socket_path);
    }
}

impl Drop for WaylandProxyHandle {
    fn drop(&mut self) {
        self.shutdown();
    }
}

struct MappedRegion {
    fd: OwnedFd,
    ptr: *mut u8,
    size: usize,
    writable: bool,
}

impl MappedRegion {
    fn new(fd: OwnedFd, size: usize, writable: bool) -> io::Result<Self> {
        let prot = if writable {
            libc::PROT_READ | libc::PROT_WRITE
        } else {
            libc::PROT_READ
        };
        let ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                size,
                prot,
                libc::MAP_SHARED,
                fd.as_raw_fd(),
                0,
            )
        };
        if ptr == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        Ok(Self {
            fd,
            ptr: ptr as *mut u8,
            size,
            writable,
        })
    }

    fn resize(&mut self, new_size: usize) -> io::Result<()> {
        if new_size <= self.size {
            return Ok(());
        }
        let prot = if self.writable {
            libc::PROT_READ | libc::PROT_WRITE
        } else {
            libc::PROT_READ
        };
        let new_ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                new_size,
                prot,
                libc::MAP_SHARED,
                self.fd.as_raw_fd(),
                0,
            )
        };
        if new_ptr == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        unsafe {
            libc::munmap(self.ptr as *mut libc::c_void, self.size);
        }
        self.ptr = new_ptr as *mut u8;
        self.size = new_size;
        Ok(())
    }
}

impl Drop for MappedRegion {
    fn drop(&mut self) {
        unsafe {
            libc::munmap(self.ptr as *mut libc::c_void, self.size);
        }
    }
}

struct MirroredPool {
    client: MappedRegion,
    mirror: MappedRegion,
    client_is_dmabuf: bool,
    mirror_is_dmabuf: bool,
}

struct PendingDmabufPlane {
    fd: OwnedFd,
    offset: u32,
    stride: u32,
}

#[derive(Clone, Copy, Debug)]
struct DamageRect {
    x: i32,
    y: i32,
    w: i32,
    h: i32,
}

impl DamageRect {
    fn union(self, other: Self) -> Self {
        let x1 = self.x.min(other.x);
        let y1 = self.y.min(other.y);
        let x2 = self.x.saturating_add(self.w).max(other.x.saturating_add(other.w));
        let y2 = self.y.saturating_add(self.h).max(other.y.saturating_add(other.h));
        Self {
            x: x1,
            y: y1,
            w: (x2 - x1).max(0),
            h: (y2 - y1).max(0),
        }
    }
}

struct BufferSlice {
    pool: Arc<Mutex<MirroredPool>>,
    client_offset: usize,
    mirror_offset: usize,
    width: usize,
    height: usize,
    client_stride: usize,
    mirror_stride: usize,
    initialized: bool,
}

#[derive(Default)]
struct TrackedSurface {
    pending_buf: Option<Option<u32>>,
    current_buf: Option<u32>,
    pending_damage: Option<DamageRect>,
}

struct ProxyState {
    registry_ids: HashSet<u32>,
    compositor_ids: HashSet<u32>,
    shm_ids: HashSet<u32>,
    dmabuf_ids: HashSet<u32>,
    dmabuf_params: HashMap<u32, Option<PendingDmabufPlane>>,
    pending_async_dmabuf: HashMap<u32, BufferSlice>,
    surfaces: HashMap<u32, TrackedSurface>,
    pools: HashMap<u32, Arc<Mutex<MirroredPool>>>,
    buffers: HashMap<u32, BufferSlice>,
}

impl ProxyState {
    fn new() -> Self {
        Self {
            registry_ids: HashSet::new(),
            compositor_ids: HashSet::new(),
            shm_ids: HashSet::new(),
            dmabuf_ids: HashSet::new(),
            dmabuf_params: HashMap::new(),
            pending_async_dmabuf: HashMap::new(),
            surfaces: HashMap::new(),
            pools: HashMap::new(),
            buffers: HashMap::new(),
        }
    }

    fn clear_id(&mut self, id: u32) {
        self.registry_ids.remove(&id);
        self.compositor_ids.remove(&id);
        self.shm_ids.remove(&id);
        self.dmabuf_ids.remove(&id);
        self.dmabuf_params.remove(&id);
        self.pending_async_dmabuf.remove(&id);
        self.surfaces.remove(&id);
        self.pools.remove(&id);
        self.buffers.remove(&id);
    }

    fn sync_buffer(&mut self, buf_id: u32, damage: Option<DamageRect>) {
        let Some(b) = self.buffers.get_mut(&buf_id) else {
            return;
        };
        let Ok(p) = b.pool.lock() else {
            return;
        };
        if b.height == 0 || b.client_stride == 0 || b.mirror_stride == 0 {
            return;
        }
        let client_bytes = b.height.saturating_mul(b.client_stride);
        let mirror_bytes = b.height.saturating_mul(b.mirror_stride);
        let Some(client_end) = b.client_offset.checked_add(client_bytes) else {
            return;
        };
        let Some(mirror_end) = b.mirror_offset.checked_add(mirror_bytes) else {
            return;
        };
        if client_end > p.client.size || mirror_end > p.mirror.size {
            return;
        }

        // Compute dirty pixel rect (always sync full buffer on first commit of a new buffer).
        let (x0, y0, x1, y1) = if !b.initialized {
            b.initialized = true;
            (0usize, 0usize, b.width, b.height)
        } else if let Some(d) = damage {
            let rx0 = d.x.clamp(0, b.width as i32) as usize;
            let ry0 = d.y.clamp(0, b.height as i32) as usize;
            let rx1 = d.x.saturating_add(d.w).clamp(0, b.width as i32) as usize;
            let ry1 = d.y.saturating_add(d.h).clamp(0, b.height as i32) as usize;
            if rx1 <= rx0 || ry1 <= ry0 {
                return;
            }
            (rx0, ry0, rx1, ry1)
        } else {
            (0usize, 0usize, b.width, b.height)
        };

        let copy_row_bytes = (x1 - x0).saturating_mul(4).min(b.client_stride).min(b.mirror_stride);
        if copy_row_bytes == 0 {
            return;
        }

        unsafe {
            if p.client_is_dmabuf {
                let mut pfd = libc::pollfd {
                    fd: p.client.fd.as_raw_fd(),
                    events: libc::POLLIN,
                    revents: 0,
                };
                libc::poll(&mut pfd, 1, 100);
                let mut start_read: u64 = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ;
                libc::ioctl(
                    p.client.fd.as_raw_fd(),
                    DMA_BUF_IOCTL_SYNC,
                    &mut start_read as *mut u64,
                );
            }
            if p.mirror_is_dmabuf {
                let mut start_write: u64 = DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE;
                libc::ioctl(
                    p.mirror.fd.as_raw_fd(),
                    DMA_BUF_IOCTL_SYNC,
                    &mut start_write as *mut u64,
                );
            }

            // Contiguous fast path when strides match and full width is damaged.
            if b.client_stride == b.mirror_stride && x0 == 0 && x1 == b.width {
                let row_off = y0.saturating_mul(b.client_stride);
                let total_copy = (y1 - y0).saturating_mul(b.client_stride);
                std::ptr::copy_nonoverlapping(
                    p.client.ptr.add(b.client_offset + row_off),
                    p.mirror.ptr.add(b.mirror_offset + row_off),
                    total_copy,
                );
            } else {
                let x_byte_off = x0.saturating_mul(4);
                for row in y0..y1 {
                    let src_off = b.client_offset + row * b.client_stride + x_byte_off;
                    let dst_off = b.mirror_offset + row * b.mirror_stride + x_byte_off;
                    std::ptr::copy_nonoverlapping(
                        p.client.ptr.add(src_off),
                        p.mirror.ptr.add(dst_off),
                        copy_row_bytes,
                    );
                }
            }

            if p.mirror_is_dmabuf {
                let mut end_write: u64 = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
                libc::ioctl(
                    p.mirror.fd.as_raw_fd(),
                    DMA_BUF_IOCTL_SYNC,
                    &mut end_write as *mut u64,
                );
            }
            if p.client_is_dmabuf {
                let mut end_read: u64 = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                libc::ioctl(
                    p.client.fd.as_raw_fd(),
                    DMA_BUF_IOCTL_SYNC,
                    &mut end_read as *mut u64,
                );
            }
        }
    }
}

struct FdStreamReader {
    fd: RawFd,
    bytes: VecDeque<u8>,
    fds: VecDeque<OwnedFd>,
}

impl FdStreamReader {
    fn new(fd: RawFd) -> Self {
        Self {
            fd,
            bytes: VecDeque::with_capacity(65536),
            fds: VecDeque::new(),
        }
    }

    fn fill(&mut self) -> io::Result<usize> {
        let mut tmp = [0u8; 65536];
        loop {
            match recv_with_fds(self.fd, &mut tmp) {
                Ok((n, fds)) => {
                    if n > 0 {
                        self.bytes.extend(&tmp[..n]);
                    }
                    self.fds.extend(fds);
                    return Ok(n);
                }
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => return Err(e),
            }
        }
    }

    fn has_buffered(&self) -> bool {
        !self.bytes.is_empty()
    }

    fn read_exact(&mut self, dst: &mut [u8]) -> io::Result<()> {
        while self.bytes.len() < dst.len() {
            let n = self.fill()?;
            if n == 0 {
                return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "eof"));
            }
        }
        for slot in dst.iter_mut() {
            *slot = self.bytes.pop_front().unwrap();
        }
        Ok(())
    }

    fn pop_fd(&mut self) -> io::Result<OwnedFd> {
        if let Some(fd) = self.fds.pop_front() {
            return Ok(fd);
        }
        // In case the FD arrived in the next recvmsg chunk.
        let n = self.fill()?;
        if let Some(fd) = self.fds.pop_front() {
            return Ok(fd);
        }
        if n == 0 {
            return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "missing fd"));
        }
        Err(io::Error::new(io::ErrorKind::InvalidData, "expected fd"))
    }
}

fn serve_guest_client(guest: UnixStream, bridge_socket_path: &Path) -> io::Result<()> {
    guest.set_nonblocking(false)?;
    let bridge = UnixStream::connect(bridge_socket_path)?;
    bridge.set_nonblocking(false)?;

    let guest_fd = guest.as_raw_fd();
    let bridge_fd = bridge.as_raw_fd();

    let mut guest_reader = FdStreamReader::new(guest_fd);
    let mut bridge_reader = FdStreamReader::new(bridge_fd);
    let mut state = ProxyState::new();

    loop {
        let mut pfds = [
            libc::pollfd {
                fd: guest_fd,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: bridge_fd,
                events: libc::POLLIN,
                revents: 0,
            },
        ];

        let timeout = if guest_reader.has_buffered() || bridge_reader.has_buffered() {
            0
        } else {
            50
        };
        let rc = unsafe { libc::poll(pfds.as_mut_ptr(), 2, timeout) };
        if rc < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            break;
        }

        // 1. Drain any incoming S2C frames from wayland-bridge and forward to guest.
        if (pfds[1].revents & (libc::POLLIN | libc::POLLHUP)) != 0 || bridge_reader.has_buffered() {
            if !bridge_reader.has_buffered() {
                if bridge_reader.fill()? == 0 {
                    break;
                }
            }
            while bridge_reader.has_buffered() {
                if handle_one_s2c_frame(&mut bridge_reader, guest_fd, &mut state)?.is_some() {
                    // Unexpected control reply outside wait; ignore.
                }
            }
        }

        // 2. Drain any incoming C2S Wayland messages from guest and forward to wayland-bridge.
        if (pfds[0].revents & (libc::POLLIN | libc::POLLHUP)) != 0 || guest_reader.has_buffered() {
            if !guest_reader.has_buffered() {
                if guest_reader.fill()? == 0 {
                    break;
                }
            }
            while guest_reader.bytes.len() >= 8 {
                let mut hdr = [0u8; 8];
                for (i, b) in hdr.iter_mut().enumerate() {
                    *b = guest_reader.bytes[i];
                }
                let obj_id = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
                let size_op = u32::from_le_bytes(hdr[4..8].try_into().unwrap());
                let msg_len = (size_op >> 16) as usize;
                let opcode = (size_op & 0xffff) as u16;
                if msg_len < 8 || msg_len > 65536 {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "invalid wayland message length",
                    ));
                }
                if guest_reader.bytes.len() < msg_len {
                    break;
                }
                let mut msg = vec![0u8; msg_len];
                guest_reader.read_exact(&mut msg)?;

                process_c2s_message(
                    obj_id,
                    opcode,
                    &msg,
                    &mut guest_reader,
                    &mut bridge_reader,
                    guest_fd,
                    bridge_fd,
                    &mut state,
                )?;
            }
        }
    }

    Ok(())
}

enum S2cReply {
    PoolFd(u32, Option<OwnedFd>),
    DmabufFd(u32, Option<(OwnedFd, u32, bool)>),
    OfferData(Vec<u8>),
}

/// Handles one S2C frame from wayland-bridge. Returns `Some(S2cReply)`
/// when a control reply arrives; forwards `TAG_WAYLAND` frames directly to `guest_fd`.
fn handle_one_s2c_frame(
    bridge_reader: &mut FdStreamReader,
    guest_fd: RawFd,
    state: &mut ProxyState,
) -> io::Result<Option<S2cReply>> {
    let mut tag = [0u8; 1];
    bridge_reader.read_exact(&mut tag)?;
    match tag[0] {
        TAG_WAYLAND => {
            let mut hdr = [0u8; 8];
            bridge_reader.read_exact(&mut hdr)?;
            let len = u32::from_le_bytes(hdr[0..4].try_into().unwrap()) as usize;
            let num_fds = u32::from_le_bytes(hdr[4..8].try_into().unwrap()) as usize;
            let mut fds = Vec::with_capacity(num_fds);
            for _ in 0..num_fds {
                fds.push(bridge_reader.pop_fd()?);
            }
            let mut payload = vec![0u8; len];
            bridge_reader.read_exact(&mut payload)?;

            // Inspect S2C events for `zwp_linux_buffer_params_v1.created(new_buf_id)` (opcode 0)
            // so async `create()` dmabuf mirrors get associated with the server-allocated buffer id.
            let mut pos = 0usize;
            while pos + 8 <= payload.len() {
                let obj = u32::from_le_bytes(payload[pos..pos + 4].try_into().unwrap());
                let size_op = u32::from_le_bytes(payload[pos + 4..pos + 8].try_into().unwrap());
                let mlen = (size_op >> 16) as usize;
                let mop = (size_op & 0xffff) as u16;
                if mlen < 8 || pos + mlen > payload.len() {
                    break;
                }
                if mop == 0 && mlen >= 12 {
                    if let Some(slice) = state.pending_async_dmabuf.remove(&obj) {
                        let new_buf_id =
                            u32::from_le_bytes(payload[pos + 8..pos + 12].try_into().unwrap());
                        state.clear_id(new_buf_id);
                        state.buffers.insert(new_buf_id, slice);
                    }
                }
                pos += mlen;
            }

            let raw_fds: Vec<RawFd> = fds.iter().map(|f| f.as_raw_fd()).collect();
            send_with_fds(guest_fd, &payload, &raw_fds)?;
            Ok(None)
        }
        TAG_CREATE_POOL => {
            let mut hdr = [0u8; 8];
            bridge_reader.read_exact(&mut hdr)?;
            let pool_id = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
            let status = i32::from_le_bytes(hdr[4..8].try_into().unwrap());
            let fd = if status == 0 {
                Some(bridge_reader.pop_fd()?)
            } else {
                None
            };
            Ok(Some(S2cReply::PoolFd(pool_id, fd)))
        }
        TAG_CREATE_DMABUF => {
            let mut hdr = [0u8; 13];
            bridge_reader.read_exact(&mut hdr)?;
            let params_id = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
            let status = i32::from_le_bytes(hdr[4..8].try_into().unwrap());
            let mirror_stride = u32::from_le_bytes(hdr[8..12].try_into().unwrap());
            let is_ahb = hdr[12] != 0;
            let info = if status == 0 {
                Some((bridge_reader.pop_fd()?, mirror_stride, is_ahb))
            } else {
                None
            };
            Ok(Some(S2cReply::DmabufFd(params_id, info)))
        }
        TAG_OFFER_RECEIVE => {
            let mut len_buf = [0u8; 4];
            bridge_reader.read_exact(&mut len_buf)?;
            let len = u32::from_le_bytes(len_buf) as usize;
            let mut data = vec![0u8; len];
            if len > 0 {
                bridge_reader.read_exact(&mut data)?;
            }
            Ok(Some(S2cReply::OfferData(data)))
        }
        _ => Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "unknown s2c frame tag",
        )),
    }
}

#[allow(clippy::too_many_arguments)]
fn process_c2s_message(
    obj_id: u32,
    opcode: u16,
    msg: &[u8],
    guest_reader: &mut FdStreamReader,
    bridge_reader: &mut FdStreamReader,
    guest_fd: RawFd,
    bridge_fd: RawFd,
    state: &mut ProxyState,
) -> io::Result<()> {
    // wl_display#1.get_registry (opcode 1)
    if obj_id == 1 && opcode == 1 && msg.len() >= 12 {
        let reg_id = u32::from_le_bytes(msg[8..12].try_into().unwrap());
        state.clear_id(reg_id);
        state.registry_ids.insert(reg_id);
        return send_c2s_wayland(bridge_fd, msg);
    }

    // wl_registry.bind (opcode 0)
    if state.registry_ids.contains(&obj_id) && opcode == 0 && msg.len() >= 24 {
        let str_len = u32::from_le_bytes(msg[12..16].try_into().unwrap()) as usize;
        let str_padded = (str_len + 3) & !3;
        if 16 + str_padded + 8 <= msg.len() && str_len > 0 {
            let iface_bytes = &msg[16..16 + str_len - 1];
            let new_id_off = 16 + str_padded + 4;
            let new_id = u32::from_le_bytes(msg[new_id_off..new_id_off + 4].try_into().unwrap());
            state.clear_id(new_id);
            if iface_bytes == b"wl_shm" {
                state.shm_ids.insert(new_id);
            } else if iface_bytes == b"wl_compositor" {
                state.compositor_ids.insert(new_id);
            } else if iface_bytes == b"zwp_linux_dmabuf_v1" {
                state.dmabuf_ids.insert(new_id);
            }
        }
        return send_c2s_wayland(bridge_fd, msg);
    }

    // wl_compositor.create_surface (opcode 0)
    if state.compositor_ids.contains(&obj_id) && opcode == 0 && msg.len() >= 12 {
        let surf_id = u32::from_le_bytes(msg[8..12].try_into().unwrap());
        state.clear_id(surf_id);
        state.surfaces.insert(surf_id, TrackedSurface::default());
        return send_c2s_wayland(bridge_fd, msg);
    }

    // wl_shm.create_pool (opcode 0) — intercept client memfd and mirror into app-owned memfd.
    if state.shm_ids.contains(&obj_id) && opcode == 0 && msg.len() >= 16 {
        let pool_id = u32::from_le_bytes(msg[8..12].try_into().unwrap());
        let size = i32::from_le_bytes(msg[12..16].try_into().unwrap());
        let client_fd = guest_reader.pop_fd()?;

        let mut req = [0u8; 13];
        req[0] = TAG_CREATE_POOL;
        req[1..5].copy_from_slice(&obj_id.to_le_bytes());
        req[5..9].copy_from_slice(&pool_id.to_le_bytes());
        req[9..13].copy_from_slice(&size.to_le_bytes());
        write_all_fd(bridge_fd, &req)?;

        // Wait for matching S2C_POOL_FD while transparently forwarding any intervening S2C events.
        let mirror_fd = loop {
            if let Some(S2cReply::PoolFd(reply_pool_id, maybe_fd)) =
                handle_one_s2c_frame(bridge_reader, guest_fd, state)?
            {
                if reply_pool_id == pool_id {
                    break maybe_fd;
                }
            }
        };

        state.clear_id(pool_id);
        if let Some(mfd) = mirror_fd {
            if size > 0 {
                if let (Ok(client_map), Ok(mirror_map)) = (
                    MappedRegion::new(client_fd, size as usize, false),
                    MappedRegion::new(mfd, size as usize, true),
                ) {
                    state.pools.insert(
                        pool_id,
                        Arc::new(Mutex::new(MirroredPool {
                            client: client_map,
                            mirror: mirror_map,
                            client_is_dmabuf: false,
                            mirror_is_dmabuf: false,
                        })),
                    );
                }
            }
        }
        return Ok(());
    }

    // zwp_linux_dmabuf_v1 requests
    if state.dmabuf_ids.contains(&obj_id) {
        if opcode == 0 {
            // destroy
            state.dmabuf_ids.remove(&obj_id);
        } else if opcode == 1 && msg.len() >= 12 {
            // create_params(params_id)
            let params_id = u32::from_le_bytes(msg[8..12].try_into().unwrap());
            state.clear_id(params_id);
            state.dmabuf_params.insert(params_id, None);
        }
        return send_c2s_wayland(bridge_fd, msg);
    }

    // zwp_linux_buffer_params_v1 requests — intercept DMA-BUF FD and mirror into app memfd.
    if state.dmabuf_params.contains_key(&obj_id) {
        match opcode {
            0 => {
                // destroy
                state.dmabuf_params.remove(&obj_id);
                return send_c2s_wayland(bridge_fd, msg);
            }
            1 if msg.len() >= 28 => {
                // add(fd, plane_idx, offset, stride, modifier_hi, modifier_lo)
                let plane_fd = guest_reader.pop_fd()?;
                let plane_idx = u32::from_le_bytes(msg[8..12].try_into().unwrap());
                let offset = u32::from_le_bytes(msg[12..16].try_into().unwrap());
                let stride = u32::from_le_bytes(msg[16..20].try_into().unwrap());
                if plane_idx == 0 {
                    state.dmabuf_params.insert(
                        obj_id,
                        Some(PendingDmabufPlane {
                            fd: plane_fd,
                            offset,
                            stride,
                        }),
                    );
                }
                // Hold until create/create_immed so we know exact height and allocate the mirror.
                return Ok(());
            }
            2 | 3 => {
                // create(width, height, format, flags) [len 24]
                // create_immed(buffer_id, width, height, format, flags) [len 28]
                let is_immed = opcode == 3;
                let min_len = if is_immed { 28 } else { 24 };
                if msg.len() < min_len {
                    return send_c2s_wayland(bridge_fd, msg);
                }
                let (buf_id, base) = if is_immed {
                    (u32::from_le_bytes(msg[8..12].try_into().unwrap()), 12usize)
                } else {
                    (0u32, 8usize)
                };
                let width = i32::from_le_bytes(msg[base..base + 4].try_into().unwrap());
                let height = i32::from_le_bytes(msg[base + 4..base + 8].try_into().unwrap());
                let drm_format = u32::from_le_bytes(msg[base + 8..base + 12].try_into().unwrap());
                let flags = u32::from_le_bytes(msg[base + 12..base + 16].try_into().unwrap());

                let Some(plane0) = state.dmabuf_params.get_mut(&obj_id).and_then(|p| p.take())
                else {
                    return send_c2s_wayland(bridge_fd, msg);
                };

                let mut req = [0u8; 34];
                req[0] = TAG_CREATE_DMABUF;
                req[1..5].copy_from_slice(&obj_id.to_le_bytes());
                req[5..9].copy_from_slice(&buf_id.to_le_bytes());
                req[9] = if is_immed { 1 } else { 0 };
                req[10..14].copy_from_slice(&width.to_le_bytes());
                req[14..18].copy_from_slice(&height.to_le_bytes());
                req[18..22].copy_from_slice(&plane0.offset.to_le_bytes());
                req[22..26].copy_from_slice(&plane0.stride.to_le_bytes());
                req[26..30].copy_from_slice(&drm_format.to_le_bytes());
                req[30..34].copy_from_slice(&flags.to_le_bytes());
                write_all_fd(bridge_fd, &req)?;

                let mirror_info = loop {
                    if let Some(S2cReply::DmabufFd(reply_params, maybe_info)) =
                        handle_one_s2c_frame(bridge_reader, guest_fd, state)?
                    {
                        if reply_params == obj_id {
                            break maybe_info;
                        }
                    }
                };

                let w_u = width.max(0) as usize;
                let h_u = height.max(0) as usize;
                let client_stride = plane0.stride as usize;
                let client_total = (plane0.offset as usize)
                    .saturating_add(h_u.saturating_mul(client_stride));
                if let Some((mfd, mirror_stride_u32, is_ahb)) = mirror_info {
                    let mirror_stride = (mirror_stride_u32 as usize).max(w_u.saturating_mul(4));
                    let mirror_offset = if is_ahb { 0 } else { plane0.offset as usize };
                    let mirror_total =
                        mirror_offset.saturating_add(h_u.saturating_mul(mirror_stride));
                    if client_total > 0 && mirror_total > 0 {
                        if let (Ok(client_map), Ok(mirror_map)) = (
                            MappedRegion::new(plane0.fd, client_total, false),
                            MappedRegion::new(mfd, mirror_total, true),
                        ) {
                            let pool_arc = Arc::new(Mutex::new(MirroredPool {
                                client: client_map,
                                mirror: mirror_map,
                                client_is_dmabuf: true,
                                mirror_is_dmabuf: is_ahb,
                            }));
                            let slice = BufferSlice {
                                pool: pool_arc,
                                client_offset: plane0.offset as usize,
                                mirror_offset,
                                width: w_u,
                                height: h_u,
                                client_stride,
                                mirror_stride,
                                initialized: false,
                            };
                            if is_immed {
                                state.clear_id(buf_id);
                                state.buffers.insert(buf_id, slice);
                            } else {
                                state.pending_async_dmabuf.insert(obj_id, slice);
                            }
                        }
                    }
                }
                return Ok(());
            }
            _ => return send_c2s_wayland(bridge_fd, msg),
        }
    }

    // wl_shm_pool requests
    if let Some(pool_arc) = state.pools.get(&obj_id).cloned() {
        match opcode {
            0 if msg.len() >= 32 => {
                // create_buffer(id, offset, width, height, stride, format)
                let buf_id = u32::from_le_bytes(msg[8..12].try_into().unwrap());
                let offset = i32::from_le_bytes(msg[12..16].try_into().unwrap()).max(0) as usize;
                let width = i32::from_le_bytes(msg[16..20].try_into().unwrap()).max(0) as usize;
                let height = i32::from_le_bytes(msg[20..24].try_into().unwrap()).max(0) as usize;
                let stride = i32::from_le_bytes(msg[24..28].try_into().unwrap()).max(0) as usize;
                state.clear_id(buf_id);
                state.buffers.insert(
                    buf_id,
                    BufferSlice {
                        pool: pool_arc,
                        client_offset: offset,
                        mirror_offset: offset,
                        width,
                        height,
                        client_stride: stride,
                        mirror_stride: stride,
                        initialized: false,
                    },
                );
                return send_c2s_wayland(bridge_fd, msg);
            }
            1 => {
                // destroy: remove from active pool table; existing buffers keep pool_arc alive.
                state.pools.remove(&obj_id);
                return send_c2s_wayland(bridge_fd, msg);
            }
            2 if msg.len() >= 12 => {
                // resize(size)
                let new_size = i32::from_le_bytes(msg[8..12].try_into().unwrap());
                let mut req = [0u8; 9];
                req[0] = TAG_RESIZE_POOL;
                req[1..5].copy_from_slice(&obj_id.to_le_bytes());
                req[5..9].copy_from_slice(&new_size.to_le_bytes());
                write_all_fd(bridge_fd, &req)?;
                if new_size > 0 {
                    if let Ok(mut pool) = pool_arc.lock() {
                        unsafe {
                            libc::ftruncate(pool.mirror.fd.as_raw_fd(), new_size as libc::off_t);
                        }
                        let _ = pool.client.resize(new_size as usize);
                        let _ = pool.mirror.resize(new_size as usize);
                    }
                }
                return Ok(());
            }
            _ => return send_c2s_wayland(bridge_fd, msg),
        }
    }

    // wl_buffer.destroy (opcode 0)
    if state.buffers.contains_key(&obj_id) && opcode == 0 {
        state.buffers.remove(&obj_id);
        return send_c2s_wayland(bridge_fd, msg);
    }

    // wl_surface requests
    if state.surfaces.contains_key(&obj_id) {
        match opcode {
            0 => {
                // destroy
                state.surfaces.remove(&obj_id);
            }
            1 if msg.len() >= 12 => {
                // attach(buffer, x, y)
                let buf_id = u32::from_le_bytes(msg[8..12].try_into().unwrap());
                if let Some(surf) = state.surfaces.get_mut(&obj_id) {
                    surf.pending_buf = Some(if buf_id == 0 { None } else { Some(buf_id) });
                }
            }
            2 | 9 if msg.len() >= 24 => {
                // damage (opcode 2) / damage_buffer (opcode 9): (x, y, width, height)
                let x = i32::from_le_bytes(msg[8..12].try_into().unwrap());
                let y = i32::from_le_bytes(msg[12..16].try_into().unwrap());
                let w = i32::from_le_bytes(msg[16..20].try_into().unwrap());
                let h = i32::from_le_bytes(msg[20..24].try_into().unwrap());
                if w > 0 && h > 0 {
                    if let Some(surf) = state.surfaces.get_mut(&obj_id) {
                        let rect = DamageRect { x, y, w, h };
                        surf.pending_damage = Some(match surf.pending_damage {
                            Some(prev) => prev.union(rect),
                            None => rect,
                        });
                    }
                }
            }
            6 => {
                // commit: mirror ONLY the damaged rect of the committed buffer into the
                // app-owned AHardwareBuffer / memfd before forwarding commit to compositor.
                let (buf_to_sync, damage) = if let Some(surf) = state.surfaces.get_mut(&obj_id) {
                    if let Some(pending) = surf.pending_buf.take() {
                        surf.current_buf = pending;
                    }
                    (surf.current_buf, surf.pending_damage.take())
                } else {
                    (None, None)
                };
                if let Some(buf_id) = buf_to_sync {
                    state.sync_buffer(buf_id, damage);
                }
            }
            _ => {}
        }
        return send_c2s_wayland(bridge_fd, msg);
    }

    // Server-allocated wl_data_offer.receive (id >= 0xff000000, opcode 1) carries a pipe FD.
    if obj_id >= 0xff00_0000 && opcode == 1 {
        let client_fd = guest_reader.pop_fd()?;
        let mut req = [0u8; 5];
        req[0] = TAG_OFFER_RECEIVE;
        req[1..5].copy_from_slice(&(msg.len() as u32).to_le_bytes());
        write_all_fd(bridge_fd, &req)?;
        write_all_fd(bridge_fd, msg)?;

        let data = loop {
            if let Some(S2cReply::OfferData(d)) =
                handle_one_s2c_frame(bridge_reader, guest_fd, state)?
            {
                break d;
            }
        };
        let _ = thread::Builder::new()
            .name("lar-root-clip-write".to_string())
            .spawn(move || {
                use std::io::Write;
                let mut f = std::fs::File::from(client_fd);
                let _ = f.write_all(&data);
            });
        return Ok(());
    }

    send_c2s_wayland(bridge_fd, msg)
}

fn send_c2s_wayland(bridge_fd: RawFd, msg: &[u8]) -> io::Result<()> {
    let mut hdr = [0u8; 5];
    hdr[0] = TAG_WAYLAND;
    hdr[1..5].copy_from_slice(&(msg.len() as u32).to_le_bytes());
    write_all_fd(bridge_fd, &hdr)?;
    write_all_fd(bridge_fd, msg)
}

fn write_all_fd(fd: RawFd, mut data: &[u8]) -> io::Result<()> {
    while !data.is_empty() {
        let n = unsafe {
            libc::send(
                fd,
                data.as_ptr() as *const libc::c_void,
                data.len(),
                libc::MSG_NOSIGNAL,
            )
        };
        if n < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(err);
        }
        if n == 0 {
            return Err(io::Error::new(io::ErrorKind::WriteZero, "short send"));
        }
        data = &data[n as usize..];
    }
    Ok(())
}

fn send_with_fds(sock: RawFd, data: &[u8], fds: &[RawFd]) -> io::Result<()> {
    if fds.is_empty() {
        return write_all_fd(sock, data);
    }

    let mut iov = libc::iovec {
        iov_base: data.as_ptr() as *mut libc::c_void,
        iov_len: data.len(),
    };

    let fd_bytes = fds.len() * std::mem::size_of::<RawFd>();
    let cmsg_space = unsafe { libc::CMSG_SPACE(fd_bytes as u32) as usize };
    let mut cmsg_buf = vec![0u64; (cmsg_space + 7) / 8];

    let mut msg: libc::msghdr = unsafe { std::mem::zeroed() };
    msg.msg_iov = &mut iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.as_mut_ptr() as *mut libc::c_void;
    msg.msg_controllen = cmsg_space as _;

    unsafe {
        let cmsg = libc::CMSG_FIRSTHDR(&msg);
        (*cmsg).cmsg_level = libc::SOL_SOCKET;
        (*cmsg).cmsg_type = libc::SCM_RIGHTS;
        (*cmsg).cmsg_len = libc::CMSG_LEN(fd_bytes as u32) as _;
        std::ptr::copy_nonoverlapping(
            fds.as_ptr() as *const u8,
            libc::CMSG_DATA(cmsg),
            fd_bytes,
        );
    }

    let n = loop {
        let r = unsafe { libc::sendmsg(sock, &msg, libc::MSG_NOSIGNAL) };
        if r < 0 {
            let err = io::Error::last_os_error();
            if err.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            return Err(err);
        }
        break r as usize;
    };

    if n < data.len() {
        write_all_fd(sock, &data[n..])?;
    }
    Ok(())
}

fn recv_with_fds(sock: RawFd, buf: &mut [u8]) -> io::Result<(usize, Vec<OwnedFd>)> {
    let mut iov = libc::iovec {
        iov_base: buf.as_mut_ptr() as *mut libc::c_void,
        iov_len: buf.len(),
    };

    let cmsg_space = unsafe { libc::CMSG_SPACE((32 * std::mem::size_of::<RawFd>()) as u32) as usize };
    let mut cmsg_buf = vec![0u64; (cmsg_space + 7) / 8];

    let mut msg: libc::msghdr = unsafe { std::mem::zeroed() };
    msg.msg_iov = &mut iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.as_mut_ptr() as *mut libc::c_void;
    msg.msg_controllen = cmsg_space as _;

    let n = unsafe { libc::recvmsg(sock, &mut msg, libc::MSG_CMSG_CLOEXEC) };
    if n < 0 {
        return Err(io::Error::last_os_error());
    }

    let mut fds = Vec::new();
    unsafe {
        let mut cmsg = libc::CMSG_FIRSTHDR(&msg);
        while !cmsg.is_null() {
            if (*cmsg).cmsg_level == libc::SOL_SOCKET && (*cmsg).cmsg_type == libc::SCM_RIGHTS {
                let data_ptr = libc::CMSG_DATA(cmsg);
                let data_len = (*cmsg).cmsg_len as usize - (data_ptr as usize - cmsg as usize);
                let count = data_len / std::mem::size_of::<RawFd>();
                for i in 0..count {
                    let mut raw_fd: RawFd = -1;
                    std::ptr::copy_nonoverlapping(
                        data_ptr.add(i * std::mem::size_of::<RawFd>()),
                        &mut raw_fd as *mut RawFd as *mut u8,
                        std::mem::size_of::<RawFd>(),
                    );
                    if raw_fd >= 0 {
                        fds.push(OwnedFd::from_raw_fd(raw_fd));
                    }
                }
            }
            cmsg = libc::CMSG_NXTHDR(&msg, cmsg);
        }
    }

    Ok((n as usize, fds))
}
