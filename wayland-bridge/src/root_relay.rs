use std::collections::HashMap;
use std::io::{self, Read, Write};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Duration;

use crate::ahb::AhbBuffer;

const TAG_WAYLAND: u8 = 0x00;
const TAG_CREATE_POOL: u8 = 0x01;
const TAG_RESIZE_POOL: u8 = 0x02;
const TAG_OFFER_RECEIVE: u8 = 0x03;
const TAG_CREATE_DMABUF: u8 = 0x04;

pub struct RootRelayHandle {
    stop: Arc<AtomicBool>,
    bridge_path: PathBuf,
    thread: Option<JoinHandle<()>>,
}

impl RootRelayHandle {
    pub fn start(wayland_socket_path: PathBuf) -> io::Result<Self> {
        let parent = wayland_socket_path
            .parent()
            .unwrap_or_else(|| Path::new("/tmp"));
        let bridge_path = parent.join("wayland-root-bridge");
        let _ = std::fs::remove_file(&bridge_path);

        let listener = UnixListener::bind(&bridge_path)?;
        listener.set_nonblocking(true)?;

        // Allow root-mode processes (and any UID inside the rootfs) to connect.
        if let Ok(c_path) = std::ffi::CString::new(bridge_path.to_string_lossy().as_bytes()) {
            unsafe {
                libc::chmod(c_path.as_ptr(), 0o660);
            }
        }

        let stop = Arc::new(AtomicBool::new(false));
        let stop_clone = Arc::clone(&stop);
        let wl_path = wayland_socket_path;
        let bridge_clone = bridge_path.clone();

        let thread = thread::Builder::new()
            .name("lar-wayland-root-relay".to_string())
            .spawn(move || {
                while !stop_clone.load(Ordering::Relaxed) {
                    match listener.accept() {
                        Ok((client, _)) => {
                            let wl_sock = wl_path.clone();
                            let _ = thread::Builder::new()
                                .name("lar-root-relay-conn".to_string())
                                .spawn(move || {
                                    let _ = handle_connection(client, &wl_sock);
                                });
                        }
                        Err(e) if e.kind() == io::ErrorKind::WouldBlock => {
                            thread::sleep(Duration::from_millis(15));
                        }
                        Err(_) => break,
                    }
                }
                let _ = std::fs::remove_file(&bridge_clone);
            })?;

        Ok(Self {
            stop,
            bridge_path,
            thread: Some(thread),
        })
    }

    pub fn shutdown(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(h) = self.thread.take() {
            let _ = h.join();
        }
        let _ = std::fs::remove_file(&self.bridge_path);
    }
}

impl Drop for RootRelayHandle {
    fn drop(&mut self) {
        self.shutdown();
    }
}

fn handle_connection(mut bridge_read: UnixStream, wayland_socket_path: &Path) -> io::Result<()> {
    bridge_read.set_nonblocking(false)?;
    let bridge_write = Arc::new(Mutex::new(bridge_read.try_clone()?));

    let mut wl_write = UnixStream::connect(wayland_socket_path)?;
    wl_write.set_nonblocking(false)?;
    let wl_read = wl_write.try_clone()?;

    // Forward S2C Wayland events (including SCM_RIGHTS FDs like wl_keyboard.keymap)
    // from the local Wayland compositor to the root-mode proxy.
    let s2c_writer = Arc::clone(&bridge_write);
    let s2c_thread = thread::Builder::new()
        .name("lar-root-relay-s2c".to_string())
        .spawn(move || {
            let mut buf = vec![0u8; 65536];
            loop {
                match recv_with_fds(wl_read.as_raw_fd(), &mut buf) {
                    Ok((0, _)) => break,
                    Ok((n, fds)) => {
                        let Ok(writer) = s2c_writer.lock() else {
                            break;
                        };
                        let mut hdr = [0u8; 9];
                        hdr[0] = TAG_WAYLAND;
                        hdr[1..5].copy_from_slice(&(n as u32).to_le_bytes());
                        hdr[5..9].copy_from_slice(&(fds.len() as u32).to_le_bytes());
                        let raw_fds: Vec<RawFd> = fds.iter().map(|f| f.as_raw_fd()).collect();
                        if send_with_fds(writer.as_raw_fd(), &hdr, &raw_fds).is_err() {
                            break;
                        }
                        if write_all_fd(writer.as_raw_fd(), &buf[..n]).is_err() {
                            break;
                        }
                    }
                    Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                    Err(_) => break,
                }
            }
            if let Ok(w) = s2c_writer.lock() {
                let _ = w.shutdown(std::net::Shutdown::Write);
            }
        })?;

    // Process C2S framed messages from core-runtime (no incoming SCM_RIGHTS FDs).
    let mut pools: HashMap<u32, OwnedFd> = HashMap::new();
    // Keep allocated AHardwareBuffers alive until compositor takes ownership via AhbRegistry
    // (keyed by dmabuf inode); capped ring prevents unbounded growth on short-lived params.
    let mut recent_ahbs: std::collections::VecDeque<Arc<AhbBuffer>> =
        std::collections::VecDeque::new();
    let mut tag = [0u8; 1];
    loop {
        if let Err(e) = bridge_read.read_exact(&mut tag) {
            if e.kind() == io::ErrorKind::Interrupted {
                continue;
            }
            break;
        }
        match tag[0] {
            TAG_WAYLAND => {
                let mut len_buf = [0u8; 4];
                bridge_read.read_exact(&mut len_buf)?;
                let len = u32::from_le_bytes(len_buf) as usize;
                let mut payload = vec![0u8; len];
                bridge_read.read_exact(&mut payload)?;
                wl_write.write_all(&payload)?;
            }
            TAG_CREATE_POOL => {
                let mut hdr = [0u8; 12];
                bridge_read.read_exact(&mut hdr)?;
                let wl_shm_id = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
                let pool_id = u32::from_le_bytes(hdr[4..8].try_into().unwrap());
                let size = i32::from_le_bytes(hdr[8..12].try_into().unwrap());

                match create_app_memfd(size) {
                    Ok(fd) => {
                        // Build genuine Wayland wl_shm.create_pool(pool_id, fd, size)
                        // and send it to our own local Wayland compositor (same SELinux domain).
                        let mut wl_msg = [0u8; 16];
                        wl_msg[0..4].copy_from_slice(&wl_shm_id.to_le_bytes());
                        wl_msg[4..8].copy_from_slice(&((16u32 << 16) | 0u32).to_le_bytes());
                        wl_msg[8..12].copy_from_slice(&pool_id.to_le_bytes());
                        wl_msg[12..16].copy_from_slice(&(size as u32).to_le_bytes());
                        send_with_fds(wl_write.as_raw_fd(), &wl_msg, &[fd.as_raw_fd()])?;

                        // Reply with S2C_POOL_FD + SCM_RIGHTS(fd) (app -> ksu works cleanly).
                        let mut reply = [0u8; 9];
                        reply[0] = TAG_CREATE_POOL;
                        reply[1..5].copy_from_slice(&pool_id.to_le_bytes());
                        reply[5..9].copy_from_slice(&0i32.to_le_bytes());
                        {
                            let writer = bridge_write.lock().map_err(|_| {
                                io::Error::new(io::ErrorKind::Other, "lock poisoned")
                            })?;
                            send_with_fds(writer.as_raw_fd(), &reply, &[fd.as_raw_fd()])?;
                        }
                        pools.insert(pool_id, fd);
                    }
                    Err(e) => {
                        let err_code = e.raw_os_error().unwrap_or(libc::EIO);
                        let mut reply = [0u8; 9];
                        reply[0] = TAG_CREATE_POOL;
                        reply[1..5].copy_from_slice(&pool_id.to_le_bytes());
                        reply[5..9].copy_from_slice(&err_code.to_le_bytes());
                        if let Ok(writer) = bridge_write.lock() {
                            let _ = write_all_fd(writer.as_raw_fd(), &reply);
                        }
                    }
                }
            }
            TAG_RESIZE_POOL => {
                let mut hdr = [0u8; 8];
                bridge_read.read_exact(&mut hdr)?;
                let pool_id = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
                let new_size = i32::from_le_bytes(hdr[4..8].try_into().unwrap());
                if let Some(fd) = pools.get(&pool_id) {
                    if new_size > 0 {
                        unsafe {
                            libc::ftruncate(fd.as_raw_fd(), new_size as libc::off_t);
                        }
                    }
                }
                // Wayland wl_shm_pool.resize(size) is opcode 2, length 12.
                let mut wl_msg = [0u8; 12];
                wl_msg[0..4].copy_from_slice(&pool_id.to_le_bytes());
                wl_msg[4..8].copy_from_slice(&((12u32 << 16) | 2u32).to_le_bytes());
                wl_msg[8..12].copy_from_slice(&(new_size as u32).to_le_bytes());
                wl_write.write_all(&wl_msg)?;
            }
            TAG_OFFER_RECEIVE => {
                let mut len_buf = [0u8; 4];
                bridge_read.read_exact(&mut len_buf)?;
                let len = u32::from_le_bytes(len_buf) as usize;
                let mut wl_msg = vec![0u8; len];
                bridge_read.read_exact(&mut wl_msg)?;

                let mut data = Vec::new();
                let mut fds = [-1 as RawFd; 2];
                if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC) } == 0 {
                    let read_fd = unsafe { OwnedFd::from_raw_fd(fds[0]) };
                    let write_fd = unsafe { OwnedFd::from_raw_fd(fds[1]) };
                    if send_with_fds(wl_write.as_raw_fd(), &wl_msg, &[write_fd.as_raw_fd()]).is_ok()
                    {
                        drop(write_fd);
                        let mut pfd = libc::pollfd {
                            fd: read_fd.as_raw_fd(),
                            events: libc::POLLIN,
                            revents: 0,
                        };
                        let mut chunk = [0u8; 4096];
                        while data.len() < 262_144 {
                            let pr = unsafe { libc::poll(&mut pfd, 1, 500) };
                            if pr <= 0 {
                                break;
                            }
                            let n = unsafe {
                                libc::read(
                                    read_fd.as_raw_fd(),
                                    chunk.as_mut_ptr() as *mut libc::c_void,
                                    chunk.len(),
                                )
                            };
                            if n <= 0 {
                                break;
                            }
                            data.extend_from_slice(&chunk[..n as usize]);
                        }
                    }
                }
                let mut reply = [0u8; 5];
                reply[0] = TAG_OFFER_RECEIVE;
                reply[1..5].copy_from_slice(&(data.len() as u32).to_le_bytes());
                if let Ok(writer) = bridge_write.lock() {
                    let _ = write_all_fd(writer.as_raw_fd(), &reply);
                    if !data.is_empty() {
                        let _ = write_all_fd(writer.as_raw_fd(), &data);
                    }
                }
            }
            TAG_CREATE_DMABUF => {
                // Allocate an app-owned AHardwareBuffer (genuine Gralloc dma_buf -> zero-copy
                // EGLImageKHR sampling on GPU with zero glTexSubImage2D!), falling back to
                // app-owned memfd only on platforms where AHardwareBuffer is unavailable.
                let mut hdr = [0u8; 33];
                bridge_read.read_exact(&mut hdr)?;
                let params_id = u32::from_le_bytes(hdr[0..4].try_into().unwrap());
                let buf_id = u32::from_le_bytes(hdr[4..8].try_into().unwrap());
                let is_immed = hdr[8] != 0;
                let width = i32::from_le_bytes(hdr[9..13].try_into().unwrap());
                let height = i32::from_le_bytes(hdr[13..17].try_into().unwrap());
                let offset = u32::from_le_bytes(hdr[17..21].try_into().unwrap());
                let stride = u32::from_le_bytes(hdr[21..25].try_into().unwrap());
                let drm_format = u32::from_le_bytes(hdr[25..29].try_into().unwrap());
                let flags = u32::from_le_bytes(hdr[29..33].try_into().unwrap());

                let allocated: io::Result<(OwnedFd, u32, u32, bool)> =
                    if let Some(ahb) = AhbBuffer::allocate(width, height) {
                        match ahb.dup_dmabuf_fd() {
                            Ok(fd) => {
                                let ahb_stride = ahb.stride_bytes;
                                recent_ahbs.push_back(ahb);
                                while recent_ahbs.len() > 16 {
                                    recent_ahbs.pop_front();
                                }
                                Ok((fd, 0u32, ahb_stride, true))
                            }
                            Err(_) => {
                                let byte_len = (offset as usize).saturating_add(
                                    (height.max(0) as usize).saturating_mul(stride as usize),
                                );
                                let size_i32 = byte_len.min(i32::MAX as usize) as i32;
                                create_app_memfd(size_i32).map(|fd| (fd, offset, stride, false))
                            }
                        }
                    } else {
                        let byte_len = (offset as usize).saturating_add(
                            (height.max(0) as usize).saturating_mul(stride as usize),
                        );
                        let size_i32 = byte_len.min(i32::MAX as usize) as i32;
                        create_app_memfd(size_i32).map(|fd| (fd, offset, stride, false))
                    };

                match allocated {
                    Ok((fd, eff_offset, eff_stride, is_ahb)) => {
                        // 1. zwp_linux_buffer_params_v1.add(fd, plane_idx=0, offset, stride, mod_hi=0, mod_lo=0)
                        let mut add_msg = [0u8; 28];
                        add_msg[0..4].copy_from_slice(&params_id.to_le_bytes());
                        add_msg[4..8].copy_from_slice(&((28u32 << 16) | 1u32).to_le_bytes());
                        add_msg[8..12].copy_from_slice(&0u32.to_le_bytes()); // plane_idx = 0
                        add_msg[12..16].copy_from_slice(&eff_offset.to_le_bytes());
                        add_msg[16..20].copy_from_slice(&eff_stride.to_le_bytes());
                        add_msg[20..24].copy_from_slice(&0u32.to_le_bytes()); // modifier_hi = 0 (LINEAR)
                        add_msg[24..28].copy_from_slice(&0u32.to_le_bytes()); // modifier_lo = 0
                        send_with_fds(wl_write.as_raw_fd(), &add_msg, &[fd.as_raw_fd()])?;

                        // 2. create_immed (opcode 3, len 28) or create (opcode 2, len 24)
                        if is_immed {
                            let mut cr_msg = [0u8; 28];
                            cr_msg[0..4].copy_from_slice(&params_id.to_le_bytes());
                            cr_msg[4..8].copy_from_slice(&((28u32 << 16) | 3u32).to_le_bytes());
                            cr_msg[8..12].copy_from_slice(&buf_id.to_le_bytes());
                            cr_msg[12..16].copy_from_slice(&(width as u32).to_le_bytes());
                            cr_msg[16..20].copy_from_slice(&(height as u32).to_le_bytes());
                            cr_msg[20..24].copy_from_slice(&drm_format.to_le_bytes());
                            cr_msg[24..28].copy_from_slice(&flags.to_le_bytes());
                            wl_write.write_all(&cr_msg)?;
                        } else {
                            let mut cr_msg = [0u8; 24];
                            cr_msg[0..4].copy_from_slice(&params_id.to_le_bytes());
                            cr_msg[4..8].copy_from_slice(&((24u32 << 16) | 2u32).to_le_bytes());
                            cr_msg[8..12].copy_from_slice(&(width as u32).to_le_bytes());
                            cr_msg[12..16].copy_from_slice(&(height as u32).to_le_bytes());
                            cr_msg[16..20].copy_from_slice(&drm_format.to_le_bytes());
                            cr_msg[20..24].copy_from_slice(&flags.to_le_bytes());
                            wl_write.write_all(&cr_msg)?;
                        }

                        // Reply with mirror FD + effective stride + flags (bit0 = is_ahb_dmabuf).
                        let mut reply = [0u8; 14];
                        reply[0] = TAG_CREATE_DMABUF;
                        reply[1..5].copy_from_slice(&params_id.to_le_bytes());
                        reply[5..9].copy_from_slice(&0i32.to_le_bytes());
                        reply[9..13].copy_from_slice(&eff_stride.to_le_bytes());
                        reply[13] = if is_ahb { 1 } else { 0 };
                        if let Ok(writer) = bridge_write.lock() {
                            let _ = send_with_fds(writer.as_raw_fd(), &reply, &[fd.as_raw_fd()]);
                        }
                    }
                    Err(e) => {
                        let err_code = e.raw_os_error().unwrap_or(libc::EIO);
                        let mut reply = [0u8; 14];
                        reply[0] = TAG_CREATE_DMABUF;
                        reply[1..5].copy_from_slice(&params_id.to_le_bytes());
                        reply[5..9].copy_from_slice(&err_code.to_le_bytes());
                        reply[9..13].copy_from_slice(&0u32.to_le_bytes());
                        reply[13] = 0;
                        if let Ok(writer) = bridge_write.lock() {
                            let _ = write_all_fd(writer.as_raw_fd(), &reply);
                        }
                    }
                }
            }
            _ => break,
        }
    }

    let _ = wl_write.shutdown(std::net::Shutdown::Both);
    let _ = s2c_thread.join();
    Ok(())
}

fn create_app_memfd(size: i32) -> io::Result<OwnedFd> {
    if size <= 0 {
        return Err(io::Error::from_raw_os_error(libc::EINVAL));
    }
    let name = b"lar-root-shm\0";
    let fd = unsafe {
        libc::syscall(
            libc::SYS_memfd_create,
            name.as_ptr() as *const libc::c_char,
            libc::MFD_CLOEXEC as libc::c_uint,
        ) as RawFd
    };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }
    let owned = unsafe { OwnedFd::from_raw_fd(fd) };
    if unsafe { libc::ftruncate(owned.as_raw_fd(), size as libc::off_t) } != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(owned)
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
