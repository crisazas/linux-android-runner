use std::ffi::CString;
use std::io;
use std::os::unix::ffi::OsStrExt;
use std::path::Path;

use crate::mem;
use crate::seccomp::{self, SeccompNotif};
use crate::syscalls::{SupervisorState, AT_EMPTY_PATH, AT_SYMLINK_NOFOLLOW};

fn is_deleted_proc_target(bytes: &[u8]) -> bool {
    bytes.ends_with(b" (deleted)")
}

/// Handle `fstat(fd, statbuf)` (used directly by glibc on aarch64 and x86_64).
/// Uses zero heap allocations on the hot path so pipes, sockets, and PTYs continue immediately.
pub fn handle_fstat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let fd = notif.data.args[0] as i32;
    let statbuf_ptr = notif.data.args[1];
    if fd >= 0 {
        let mut proc_buf = [0u8; 64];
        let mut cursor = std::io::Cursor::new(&mut proc_buf[..63]);
        use std::io::Write;
        if write!(cursor, "/proc/{}/fd/{}", notif.pid, fd).is_ok() {
            let mut link_buf = [0u8; 512];
            let n = unsafe {
                libc::readlink(
                    proc_buf.as_ptr() as *const libc::c_char,
                    link_buf.as_mut_ptr() as *mut libc::c_char,
                    link_buf.len() - 1,
                )
            };
            if n > 0 && link_buf[0] == b'/' {
                let target_bytes = &link_buf[..n as usize];
                // Unlinked open fds ("... (deleted)", e.g. apt/gpgv temp files) have no path on disk:
                // let the tracee execute native kernel fstat(fd) directly on its open inode!
                if is_deleted_proc_target(target_bytes) {
                    return seccomp::respond_continue(state.listener_fd, notif.id);
                }
                let target = Path::new(std::ffi::OsStr::from_bytes(target_bytes));
                if state.vfs.is_inside_rootfs(target) {
                    return stat_host_path_or_continue(state, notif, target, statbuf_ptr, 0, true);
                }
            }
        }
    }
    seccomp::respond_continue(state.listener_fd, notif.id)
}

/// Handle `newfstatat(dirfd, pathname, statbuf, flags)`.
pub fn handle_newfstatat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let statbuf_ptr = notif.data.args[2];
    let flags = notif.data.args[3] as i32;

    if (flags & AT_EMPTY_PATH) != 0 {
        let s = mem::read_c_string(notif.pid, path_ptr, 4).unwrap_or_default();
        if s.is_empty() {
            // Operating on an open fd (glibc fstat on aarch64). Use zero-heap stack buffers
            // to stat in-rootfs paths with st_uid/st_gid = 0, falling back to native kernel
            // fstat for sockets, pipes, and unlinked (" (deleted)") fds.
            if dirfd >= 0 {
                let mut proc_buf = [0u8; 64];
                let mut cursor = std::io::Cursor::new(&mut proc_buf[..63]);
                use std::io::Write;
                if write!(cursor, "/proc/{}/fd/{}", notif.pid, dirfd).is_ok() {
                    let mut link_buf = [0u8; 512];
                    let n = unsafe {
                        libc::readlink(
                            proc_buf.as_ptr() as *const libc::c_char,
                            link_buf.as_mut_ptr() as *mut libc::c_char,
                            link_buf.len() - 1,
                        )
                    };
                    if n > 0 && link_buf[0] == b'/' {
                        let target_bytes = &link_buf[..n as usize];
                        if is_deleted_proc_target(target_bytes) {
                            return seccomp::respond_continue(state.listener_fd, notif.id);
                        }
                        let target = Path::new(std::ffi::OsStr::from_bytes(target_bytes));
                        if state.vfs.is_inside_rootfs(target) {
                            return stat_host_path_or_continue(
                                state,
                                notif,
                                target,
                                statbuf_ptr,
                                0,
                                true,
                            );
                        }
                    }
                }
            }
            return seccomp::respond_continue(state.listener_fd, notif.id);
        }
    }

    stat_impl(state, notif, dirfd, path_ptr, statbuf_ptr, flags)
}

#[cfg(target_arch = "x86_64")]
pub fn handle_legacy_stat(
    state: &SupervisorState,
    notif: &SeccompNotif,
    nofollow: bool,
) -> io::Result<()> {
    let path_ptr = notif.data.args[0];
    let statbuf_ptr = notif.data.args[1];
    let flags = if nofollow { AT_SYMLINK_NOFOLLOW } else { 0 };
    stat_impl(state, notif, libc::AT_FDCWD, path_ptr, statbuf_ptr, flags)
}

fn stat_impl(
    state: &SupervisorState,
    notif: &SeccompNotif,
    dirfd: i32,
    path_ptr: u64,
    statbuf_ptr: u64,
    flags: i32,
) -> io::Result<()> {
    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let follow_last = (flags & AT_SYMLINK_NOFOLLOW) == 0;
    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, follow_last) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    stat_host_path(state, notif, &host_path, statbuf_ptr, flags)
}

fn stat_host_path(
    state: &SupervisorState,
    notif: &SeccompNotif,
    host_path: &Path,
    statbuf_ptr: u64,
    flags: i32,
) -> io::Result<()> {
    stat_host_path_or_continue(state, notif, host_path, statbuf_ptr, flags, false)
}

fn stat_host_path_or_continue(
    state: &SupervisorState,
    notif: &SeccompNotif,
    host_path: &Path,
    statbuf_ptr: u64,
    flags: i32,
    continue_on_enoent: bool,
) -> io::Result<()> {
    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    // Invoke raw kernel SYS_newfstatat into an exact-sized kernel struct stat buffer
    // so there is zero ABI mismatch between host libc and guest libc.
    let mut kstat: libc::stat = unsafe { std::mem::zeroed() };
    let res = unsafe {
        libc::syscall(
            libc::SYS_newfstatat,
            libc::AT_FDCWD,
            c_host.as_ptr(),
            &mut kstat as *mut libc::stat,
            flags,
        )
    };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::ENOENT);
        if continue_on_enoent && (errno == libc::ENOENT || errno == libc::EACCES) {
            return seccomp::respond_continue(state.listener_fd, notif.id);
        }
        if (errno == libc::EACCES || errno == libc::ENOENT || errno == libc::EPERM)
            && (host_path == Path::new("/dev/dri/renderD128")
                || host_path == Path::new("/sys/dev/char/226:128/device/drm"))
        {
            if host_path == Path::new("/dev/dri/renderD128") {
                kstat.st_mode = libc::S_IFCHR | 0o666;
                kstat.st_rdev = ((226u64 << 8) | 128u64) as _;
                kstat.st_nlink = 1;
            } else {
                kstat.st_mode = libc::S_IFDIR | 0o755;
                kstat.st_nlink = 2;
            }
            kstat.st_uid = 0;
            kstat.st_gid = 0;
        } else {
            return seccomp::respond_errno(state.listener_fd, notif.id, errno);
        }
    }

    // Virtualize host app UID/GID to 0 (root) so apt, dpkg, pulseaudio, and dbus see consistent ownership.
    if kstat.st_uid == state.host_uid {
        kstat.st_uid = 0;
    }
    if kstat.st_gid == state.host_gid {
        kstat.st_gid = 0;
    }
    if kstat.st_nlink == 1 && state.is_emulated_hardlink(host_path) {
        kstat.st_nlink = 2;
    }
    // Virtual DRM render node handle (`.lar_vpu_renderD128`) reports as char device 226:128
    // so `drmGetNodeTypeFromFd` -> `vaGetDisplayDRM` -> `lar_drv_video.so` works rootless.
    if host_path.file_name().and_then(|n| n.to_str()) == Some(".lar_vpu_renderD128") {
        kstat.st_mode = libc::S_IFCHR | 0o666;
        kstat.st_rdev = ((226u64 << 8) | 128u64) as _;
    }

    if !seccomp::notif_id_valid(state.listener_fd, notif.id) {
        return Ok(());
    }

    let bytes = unsafe {
        std::slice::from_raw_parts(
            &kstat as *const libc::stat as *const u8,
            std::mem::size_of::<libc::stat>(),
        )
    };
    if let Err(e) = mem::write_remote_bytes(notif.pid, statbuf_ptr, bytes) {
        return seccomp::respond_errno(
            state.listener_fd,
            notif.id,
            e.raw_os_error().unwrap_or(libc::EFAULT),
        );
    }

    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `statx(dirfd, pathname, flags, mask, statxbuf)`.
pub fn handle_statx(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let flags = notif.data.args[2] as i32;
    let mask = notif.data.args[3] as u32;
    let statxbuf_ptr = notif.data.args[4];

    if (flags & AT_EMPTY_PATH) != 0 {
        let s = mem::read_c_string(notif.pid, path_ptr, 4).unwrap_or_default();
        if s.is_empty() {
            let proc_fd = std::path::PathBuf::from(format!("/proc/{}/fd/{}", notif.pid, dirfd));
            if let Ok(target) = std::fs::read_link(&proc_fd) {
                if is_deleted_proc_target(target.as_os_str().as_bytes()) {
                    return seccomp::respond_continue(state.listener_fd, notif.id);
                }
                if state.vfs.is_inside_rootfs(&target) {
                    return statx_host_path_or_continue(
                        state,
                        notif,
                        &target,
                        flags & !AT_EMPTY_PATH,
                        mask,
                        statxbuf_ptr,
                        true,
                    );
                }
            }
            return seccomp::respond_continue(state.listener_fd, notif.id);
        }
    }

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let follow_last = (flags & AT_SYMLINK_NOFOLLOW) == 0;
    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, follow_last) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    statx_host_path(state, notif, &host_path, flags, mask, statxbuf_ptr)
}

fn statx_host_path(
    state: &SupervisorState,
    notif: &SeccompNotif,
    host_path: &Path,
    flags: i32,
    mask: u32,
    statxbuf_ptr: u64,
) -> io::Result<()> {
    statx_host_path_or_continue(state, notif, host_path, flags, mask, statxbuf_ptr, false)
}

fn statx_host_path_or_continue(
    state: &SupervisorState,
    notif: &SeccompNotif,
    host_path: &Path,
    flags: i32,
    mask: u32,
    statxbuf_ptr: u64,
    continue_on_enoent: bool,
) -> io::Result<()> {
    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    // Kernel struct statx is 256 bytes across all Linux architectures.
    // Offsets: stx_uid = 20 (u32), stx_gid = 24 (u32).
    let mut statx_buf = [0u8; 256];
    let res = unsafe {
        libc::syscall(
            libc::SYS_statx,
            libc::AT_FDCWD,
            c_host.as_ptr(),
            flags,
            mask,
            statx_buf.as_mut_ptr(),
        )
    };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::ENOENT);
        if continue_on_enoent && (errno == libc::ENOENT || errno == libc::EACCES) {
            return seccomp::respond_continue(state.listener_fd, notif.id);
        }
        if (errno == libc::EACCES || errno == libc::ENOENT || errno == libc::EPERM)
            && (host_path == Path::new("/dev/dri/renderD128")
                || host_path == Path::new("/sys/dev/char/226:128/device/drm"))
        {
            // Populate basic statx mask (TYPE|MODE|NLINK|UID|GID)
            statx_buf[0..4].copy_from_slice(&0x1fu32.to_ne_bytes());
            if host_path == Path::new("/dev/dri/renderD128") {
                statx_buf[16..20].copy_from_slice(&1u32.to_ne_bytes());
                statx_buf[28..30].copy_from_slice(&((libc::S_IFCHR as u16) | 0o666).to_ne_bytes());
                statx_buf[128..132].copy_from_slice(&226u32.to_ne_bytes());
                statx_buf[132..136].copy_from_slice(&128u32.to_ne_bytes());
            } else {
                statx_buf[16..20].copy_from_slice(&2u32.to_ne_bytes());
                statx_buf[28..30].copy_from_slice(&((libc::S_IFDIR as u16) | 0o755).to_ne_bytes());
            }
        } else {
            return seccomp::respond_errno(state.listener_fd, notif.id, errno);
        }
    }

    let uid = u32::from_ne_bytes(statx_buf[20..24].try_into().unwrap());
    let gid = u32::from_ne_bytes(statx_buf[24..28].try_into().unwrap());
    if uid == state.host_uid {
        statx_buf[20..24].copy_from_slice(&0u32.to_ne_bytes());
    }
    if gid == state.host_gid {
        statx_buf[24..28].copy_from_slice(&0u32.to_ne_bytes());
    }
    // Offset 16 in struct statx is stx_nlink (u32).
    let nlink = u32::from_ne_bytes(statx_buf[16..20].try_into().unwrap());
    if nlink == 1 && state.is_emulated_hardlink(host_path) {
        statx_buf[16..20].copy_from_slice(&2u32.to_ne_bytes());
    }
    if host_path.file_name().and_then(|n| n.to_str()) == Some(".lar_vpu_renderD128") {
        statx_buf[28..30].copy_from_slice(&((libc::S_IFCHR as u16) | 0o666).to_ne_bytes());
        statx_buf[128..132].copy_from_slice(&226u32.to_ne_bytes());
        statx_buf[132..136].copy_from_slice(&128u32.to_ne_bytes());
    }

    if !seccomp::notif_id_valid(state.listener_fd, notif.id) {
        return Ok(());
    }

    if let Err(e) = mem::write_remote_bytes(notif.pid, statxbuf_ptr, &statx_buf) {
        return seccomp::respond_errno(
            state.listener_fd,
            notif.id,
            e.raw_os_error().unwrap_or(libc::EFAULT),
        );
    }

    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `statfs(path, buf)` so `apt-get` / `dpkg` see real free disk space on Android `/data`.
pub fn handle_statfs(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let path_ptr = notif.data.args[0];
    let buf_ptr = notif.data.args[1];

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let host_path = match translate_or_passthrough(state, notif.pid, libc::AT_FDCWD, &guest_path, true) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let mut st: libc::statfs = unsafe { std::mem::zeroed() };
    let res = unsafe { libc::statfs(c_host.as_ptr(), &mut st as *mut libc::statfs) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::ENOENT);
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }

    let bytes = unsafe {
        std::slice::from_raw_parts(
            &st as *const libc::statfs as *const u8,
            std::mem::size_of::<libc::statfs>(),
        )
    };
    if let Err(e) = mem::write_remote_bytes(notif.pid, buf_ptr, bytes) {
        return seccomp::respond_errno(
            state.listener_fd,
            notif.id,
            e.raw_os_error().unwrap_or(libc::EFAULT),
        );
    }
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `faccessat(dirfd, pathname, mode)` and `faccessat2(dirfd, pathname, mode, flags)`.
pub fn handle_faccessat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let mode = notif.data.args[2] as i32;
    let flags = if notif.data.nr as i64 == crate::syscalls::SYS_FACCESSAT2 {
        notif.data.args[3] as i32
    } else {
        0
    };
    access_impl(state, notif, dirfd, path_ptr, mode, flags)
}

#[cfg(target_arch = "x86_64")]
pub fn handle_legacy_access(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let path_ptr = notif.data.args[0];
    let mode = notif.data.args[1] as i32;
    access_impl(state, notif, libc::AT_FDCWD, path_ptr, mode, 0)
}

fn access_impl(
    state: &SupervisorState,
    notif: &SeccompNotif,
    dirfd: i32,
    path_ptr: u64,
    mode: i32,
    flags: i32,
) -> io::Result<()> {
    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let follow_last = (flags & AT_SYMLINK_NOFOLLOW) == 0;
    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, follow_last) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    // Use raw SYS_faccessat (3 args, no flags) because real UID == effective UID in
    // rootless mode and Android Bionic's libc::faccessat rejects AT_EACCESS / extra flags.
    let res = unsafe { libc::syscall(libc::SYS_faccessat, libc::AT_FDCWD, c_host.as_ptr(), mode) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::ENOENT);
        if state.verbose {
            eprintln!(
                "[faccessat] pid={} {:?} -> {} mode={} flags={:#x} errno={}",
                notif.pid,
                guest_path,
                host_path.display(),
                mode,
                flags,
                errno
            );
        }
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }

    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `readlinkat(dirfd, pathname, buf, bufsiz)`.
pub fn handle_readlinkat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let buf_ptr = notif.data.args[2];
    let bufsiz = notif.data.args[3] as usize;
    readlink_impl(state, notif, dirfd, path_ptr, buf_ptr, bufsiz)
}

#[cfg(target_arch = "x86_64")]
pub fn handle_legacy_readlink(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let path_ptr = notif.data.args[0];
    let buf_ptr = notif.data.args[1];
    let bufsiz = notif.data.args[2] as usize;
    readlink_impl(state, notif, libc::AT_FDCWD, path_ptr, buf_ptr, bufsiz)
}

fn readlink_impl(
    state: &SupervisorState,
    notif: &SeccompNotif,
    dirfd: i32,
    path_ptr: u64,
    buf_ptr: u64,
    bufsiz: usize,
) -> io::Result<()> {
    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    // Return the real virtual guest binary path for `/proc/self/exe` (and `/proc/<pid>/exe`)
    // instead of the `ld-linux` / `ld-musl` dynamic linker (critical for Firefox XPCOM & GLib).
    if let Some(virtual_exe) = state.resolve_proc_exe_target(notif.pid, &guest_path) {
        let bytes = virtual_exe.as_bytes();
        let copy_len = bytes.len().min(bufsiz);
        if let Err(e) = mem::write_remote_bytes(notif.pid, buf_ptr, &bytes[..copy_len]) {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
        return seccomp::respond_value(state.listener_fd, notif.id, copy_len as i64);
    }

    // Never follow the final symlink for readlink!
    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, false) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let target = match std::fs::read_link(&host_path) {
        Ok(t) => t,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EINVAL),
            );
        }
    };

    // If readlink returned a host path inside rootfs (e.g. from /proc/self/exe), virtualize it.
    let virtual_target = state
        .vfs
        .host_to_virtual(&target)
        .unwrap_or_else(|| target.to_string_lossy().into_owned());

    let bytes = virtual_target.as_bytes();
    let copy_len = bytes.len().min(bufsiz);

    if !seccomp::notif_id_valid(state.listener_fd, notif.id) {
        return Ok(());
    }

    if let Err(e) = mem::write_remote_bytes(notif.pid, buf_ptr, &bytes[..copy_len]) {
        return seccomp::respond_errno(
            state.listener_fd,
            notif.id,
            e.raw_os_error().unwrap_or(libc::EFAULT),
        );
    }

    seccomp::respond_value(state.listener_fd, notif.id, copy_len as i64)
}

/// Handle `chdir(path)` by updating the per-TGID virtual working directory in the supervisor.
pub fn handle_chdir(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let path_ptr = notif.data.args[0];
    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let base_cwd = state.cwd_for(notif.pid);
    let translated = match state.vfs.translate(&base_cwd, &guest_path, true) {
        Ok(t) => t,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::ENOENT),
            );
        }
    };

    if !translated.host_path.is_dir() {
        let errno = if translated.host_path.exists() {
            libc::ENOTDIR
        } else {
            libc::ENOENT
        };
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }

    if state.verbose {
        eprintln!(
            "[chdir] pid={} {:?} -> virtual={}",
            notif.pid, guest_path, translated.virtual_path
        );
    }
    state.set_cwd(notif.pid, translated.virtual_path);
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `fchdir(fd)` (used by dpkg, tar, find, python, glib) so tracked CWD stays accurate.
pub fn handle_fchdir(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let fd = notif.data.args[0] as i32;
    let proc_fd = std::path::PathBuf::from(format!("/proc/{}/fd/{}", notif.pid, fd));
    let host_dir = match std::fs::read_link(&proc_fd) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EBADF),
            );
        }
    };
    if !host_dir.is_dir() {
        return seccomp::respond_errno(state.listener_fd, notif.id, libc::ENOTDIR);
    }
    let vdir = state
        .vfs
        .host_to_virtual(&host_dir)
        .unwrap_or_else(|| host_dir.to_string_lossy().into_owned());
    state.set_cwd(notif.pid, vdir);
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `getcwd(buf, size)` using the supervisor's tracked virtual CWD.
pub fn handle_getcwd(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let buf_ptr = notif.data.args[0];
    let size = notif.data.args[1] as usize;

    let cwd = state.cwd_for(notif.pid);
    let mut bytes = cwd.as_bytes().to_vec();
    bytes.push(0);

    if bytes.len() > size {
        return seccomp::respond_errno(state.listener_fd, notif.id, libc::ERANGE);
    }

    if !seccomp::notif_id_valid(state.listener_fd, notif.id) {
        return Ok(());
    }

    if let Err(e) = mem::write_remote_bytes(notif.pid, buf_ptr, &bytes) {
        return seccomp::respond_errno(
            state.listener_fd,
            notif.id,
            e.raw_os_error().unwrap_or(libc::EFAULT),
        );
    }

    seccomp::respond_value(state.listener_fd, notif.id, bytes.len() as i64)
}

/// Handle `mkdirat(dirfd, pathname, mode)`.
pub fn handle_mkdirat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let mode = notif.data.args[2] as libc::mode_t;

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, false) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let res = unsafe { libc::mkdirat(libc::AT_FDCWD, c_host.as_ptr(), mode) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::EIO);
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }
    state.vfs.invalidate_cache();
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `unlinkat(dirfd, pathname, flags)`.
pub fn handle_unlinkat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let flags = notif.data.args[2] as i32;

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, false) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let res = unsafe { libc::unlinkat(libc::AT_FDCWD, c_host.as_ptr(), flags) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::ENOENT);
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }
    state.vfs.invalidate_cache();
    state.unmark_emulated_hardlink(&host_path);
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `renameat(olddirfd, oldpath, newdirfd, newpath)` and
/// `renameat2(olddirfd, oldpath, newdirfd, newpath, flags)`.
pub fn handle_renameat2(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let olddirfd = notif.data.args[0] as i32;
    let old_ptr = notif.data.args[1];
    let newdirfd = notif.data.args[2] as i32;
    let new_ptr = notif.data.args[3];
    let flags = if notif.data.nr as i64 == libc::SYS_renameat2 {
        notif.data.args[4] as u32
    } else {
        0
    };

    let old_guest = match mem::read_c_string(notif.pid, old_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };
    let new_guest = match mem::read_c_string(notif.pid, new_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let old_host = match translate_or_passthrough(state, notif.pid, olddirfd, &old_guest, false) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };
    let new_host = match translate_or_passthrough(state, notif.pid, newdirfd, &new_guest, false) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_old = match CString::new(old_host.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };
    let c_new = match CString::new(new_host.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let res = unsafe {
        libc::syscall(
            libc::SYS_renameat2,
            libc::AT_FDCWD,
            c_old.as_ptr(),
            libc::AT_FDCWD,
            c_new.as_ptr(),
            flags,
        )
    };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::EIO);
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }
    state.vfs.invalidate_cache();
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `symlinkat(target, newdirfd, linkpath)`.
/// Keeps `target` as a virtual guest path so guest symlinks remain portable inside the rootfs.
pub fn handle_symlinkat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let target_ptr = notif.data.args[0];
    let newdirfd = notif.data.args[1] as i32;
    let link_ptr = notif.data.args[2];

    let target_str = match mem::read_c_string(notif.pid, target_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };
    let link_guest = match mem::read_c_string(notif.pid, link_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let link_host = match translate_or_passthrough(state, notif.pid, newdirfd, &link_guest, false) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_target = match CString::new(target_str.as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };
    let c_link = match CString::new(link_host.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let res = unsafe { libc::symlinkat(c_target.as_ptr(), libc::AT_FDCWD, c_link.as_ptr()) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::EIO);
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }
    state.vfs.invalidate_cache();
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `linkat(olddirfd, oldpath, newdirfd, newpath, flags)`.
/// On Android SELinux (`app_data_file`), hardlinks are denied with `EACCES`; fall back to a
/// relative symlink so package managers (`apk`, `dpkg`, `tar`) continue seamlessly.
pub fn handle_linkat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let olddirfd = notif.data.args[0] as i32;
    let old_ptr = notif.data.args[1];
    let newdirfd = notif.data.args[2] as i32;
    let new_ptr = notif.data.args[3];
    let flags = notif.data.args[4] as i32;

    let old_guest = match mem::read_c_string(notif.pid, old_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };
    let new_guest = match mem::read_c_string(notif.pid, new_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let follow_old = (flags & libc::AT_SYMLINK_FOLLOW) != 0;
    let old_host = match translate_or_passthrough(state, notif.pid, olddirfd, &old_guest, follow_old) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };
    let new_host = match translate_or_passthrough(state, notif.pid, newdirfd, &new_guest, false) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_old = match CString::new(old_host.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };
    let c_new = match CString::new(new_host.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let res = unsafe {
        libc::linkat(
            libc::AT_FDCWD,
            c_old.as_ptr(),
            libc::AT_FDCWD,
            c_new.as_ptr(),
            flags & !AT_EMPTY_PATH,
        )
    };
    if res == 0 {
        return seccomp::respond_value(state.listener_fd, notif.id, 0);
    }

    let errno = io::Error::last_os_error()
        .raw_os_error()
        .unwrap_or(libc::EIO);
    if errno == libc::EACCES || errno == libc::EPERM || errno == libc::EXDEV {
        let rel_target = compute_relative_path(
            new_host.parent().unwrap_or_else(|| Path::new("/")),
            &old_host,
        );
        if std::os::unix::fs::symlink(&rel_target, &new_host).is_ok() {
            state.vfs.invalidate_cache();
            state.mark_emulated_hardlink(old_host);
            return seccomp::respond_value(state.listener_fd, notif.id, 0);
        }
    }
    seccomp::respond_errno(state.listener_fd, notif.id, errno)
}

/// Handle `mknodat(dirfd, pathname, mode, dev)` (needed for FIFOs/mkfifo/PulseAudio/tar).
pub fn handle_mknodat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let mode = notif.data.args[2] as libc::mode_t;
    let dev = notif.data.args[3] as libc::dev_t;

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, false) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let ftype = mode & libc::S_IFMT;
    if ftype == libc::S_IFCHR || ftype == libc::S_IFBLK {
        // Device node creation requires CAP_MKNOD; return benign EPERM or create regular file?
        return seccomp::respond_errno(state.listener_fd, notif.id, libc::EPERM);
    }

    let res = unsafe { libc::mknodat(libc::AT_FDCWD, c_host.as_ptr(), mode, dev) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::EIO);
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }
    state.vfs.invalidate_cache();
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `truncate(path, length)`.
pub fn handle_truncate(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let path_ptr = notif.data.args[0];
    let length = notif.data.args[1] as libc::off_t;

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let host_path = match translate_or_passthrough(state, notif.pid, libc::AT_FDCWD, &guest_path, true) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let res = unsafe { libc::truncate(c_host.as_ptr(), length) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::EIO);
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `getresuid(ruid, euid, suid)` and `getresgid(rgid, egid, sgid)` -> virtual root (0, 0, 0).
pub fn handle_getres_id(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let zero = 0u32.to_ne_bytes();
    for i in 0..3 {
        let ptr = notif.data.args[i];
        if ptr != 0 {
            if let Err(e) = mem::write_remote_bytes(notif.pid, ptr, &zero) {
                return seccomp::respond_errno(
                    state.listener_fd,
                    notif.id,
                    e.raw_os_error().unwrap_or(libc::EFAULT),
                );
            }
        }
    }
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `fchmodat(dirfd, pathname, mode, flags)`.
/// Strips setuid/setgid bits (`0o1777` mask) which are rejected in rootless Android sandboxes.
pub fn handle_fchmodat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let mode = (notif.data.args[2] as libc::mode_t) & 0o1777;
    let flags = notif.data.args[3] as i32;

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let follow_last = (flags & AT_SYMLINK_NOFOLLOW) == 0;
    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, follow_last) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    // Linux does not support changing permissions of symlinks; treat AT_SYMLINK_NOFOLLOW on a
    // symlink as a benign no-op so package managers don't fail.
    if !follow_last {
        if let Ok(meta) = std::fs::symlink_metadata(&host_path) {
            if meta.file_type().is_symlink() {
                return seccomp::respond_value(state.listener_fd, notif.id, 0);
            }
        }
    }

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let res = unsafe { libc::chmod(c_host.as_ptr(), mode) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::EIO);
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `fchownat(dirfd, pathname, owner, group, flags)` as a rootless virtual no-op
/// (verifying that the target exists so missing files still report `ENOENT`).
pub fn handle_fchownat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let flags = notif.data.args[4] as i32;

    if (flags & AT_EMPTY_PATH) != 0 {
        let s = mem::read_c_string(notif.pid, path_ptr, 4).unwrap_or_default();
        if s.is_empty() {
            return seccomp::respond_value(state.listener_fd, notif.id, 0);
        }
    }

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let follow_last = (flags & AT_SYMLINK_NOFOLLOW) == 0;
    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, follow_last) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let exists = if follow_last {
        std::fs::metadata(&host_path).is_ok()
    } else {
        std::fs::symlink_metadata(&host_path).is_ok()
    };
    if !exists {
        return seccomp::respond_errno(state.listener_fd, notif.id, libc::ENOENT);
    }
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `utimensat(dirfd, pathname, times, flags)`.
pub fn handle_utimensat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let times_ptr = notif.data.args[2];
    let flags = notif.data.args[3] as i32;

    if path_ptr == 0 {
        // futimens(dirfd, times) operates directly on an open fd.
        return seccomp::respond_continue(state.listener_fd, notif.id);
    }

    let guest_path = match mem::read_c_string(notif.pid, path_ptr, libc::PATH_MAX as usize) {
        Ok(p) => p,
        Err(e) => {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
    };

    let follow_last = (flags & AT_SYMLINK_NOFOLLOW) == 0;
    let host_path = match translate_or_passthrough(state, notif.pid, dirfd, &guest_path, follow_last) {
        Ok(p) => p,
        Err(errno) => return seccomp::respond_errno(state.listener_fd, notif.id, errno),
    };

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let mut times_buf = [libc::timespec { tv_sec: 0, tv_nsec: 0 }; 2];
    let raw_times_ptr = if times_ptr == 0 {
        std::ptr::null()
    } else {
        let mut raw = [0u8; std::mem::size_of::<[libc::timespec; 2]>()];
        if let Err(e) = mem::read_remote_bytes(notif.pid, times_ptr as usize, &mut raw) {
            return seccomp::respond_errno(
                state.listener_fd,
                notif.id,
                e.raw_os_error().unwrap_or(libc::EFAULT),
            );
        }
        unsafe {
            std::ptr::copy_nonoverlapping(
                raw.as_ptr(),
                times_buf.as_mut_ptr() as *mut u8,
                raw.len(),
            );
        }
        times_buf.as_ptr()
    };

    let res = unsafe { libc::utimensat(libc::AT_FDCWD, c_host.as_ptr(), raw_times_ptr, flags) };
    if res < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::EIO);
        if errno == libc::EPERM {
            return seccomp::respond_value(state.listener_fd, notif.id, 0);
        }
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

fn compute_relative_path(from_dir: &Path, to_target: &Path) -> std::path::PathBuf {
    use std::path::Component;
    let from_parts: Vec<_> = from_dir.components().collect();
    let to_parts: Vec<_> = to_target.components().collect();
    let mut common = 0;
    while common < from_parts.len() && common < to_parts.len() && from_parts[common] == to_parts[common] {
        common += 1;
    }
    let mut rel = std::path::PathBuf::new();
    for _ in common..from_parts.len() {
        rel.push(Component::ParentDir);
    }
    for part in &to_parts[common..] {
        rel.push(part);
    }
    if rel.as_os_str().is_empty() {
        std::path::PathBuf::from(".")
    } else {
        rel
    }
}

fn translate_or_passthrough(
    state: &SupervisorState,
    pid: u32,
    dirfd: i32,
    guest_path: &str,
    follow_last: bool,
) -> Result<std::path::PathBuf, i32> {
    let raw = Path::new(guest_path);
    if state.vfs.is_inside_rootfs(raw) {
        return Ok(raw.to_path_buf());
    }
    let base_cwd = state
        .resolve_dirfd_base(pid, dirfd, guest_path)
        .map_err(|e| e.raw_os_error().unwrap_or(libc::EBADF))?;
    let translated = state
        .vfs
        .translate(&base_cwd, guest_path, follow_last)
        .map_err(|e| e.raw_os_error().unwrap_or(libc::ENOENT))?;
    Ok(state.rewrite_proc_self(pid, translated.host_path))
}
