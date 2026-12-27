use std::ffi::CString;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::ffi::OsStrExt;

use crate::mem;
use crate::seccomp::{self, SeccompNotif};
use crate::syscalls::SupervisorState;

/// Handle `openat(dirfd, pathname, flags, mode)` using `SECCOMP_IOCTL_NOTIF_ADDFD`.
pub fn handle_openat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let flags = notif.data.args[2] as i32;
    let mode = notif.data.args[3] as libc::mode_t;
    open_impl(state, notif, dirfd, path_ptr, flags, mode)
}

#[cfg(target_arch = "x86_64")]
pub fn handle_open(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let path_ptr = notif.data.args[0];
    let flags = notif.data.args[1] as i32;
    let mode = notif.data.args[2] as libc::mode_t;
    open_impl(state, notif, libc::AT_FDCWD, path_ptr, flags, mode)
}

fn open_impl(
    state: &SupervisorState,
    notif: &SeccompNotif,
    dirfd: i32,
    path_ptr: u64,
    flags: i32,
    mode: libc::mode_t,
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

    if !seccomp::notif_id_valid(state.listener_fd, notif.id) {
        return Ok(());
    }

    // If the loader itself is opening a host path already inside rootfs (e.g. ld-musl opening
    // the target binary or shared libraries from --library-path), let it open directly or map cleanly.
    let raw_as_path = std::path::Path::new(&guest_path);
    let (host_path, read_only) = if state.vfs.is_inside_rootfs(raw_as_path) {
        (raw_as_path.to_path_buf(), false)
    } else {
        let base_cwd = match state.resolve_dirfd_base(notif.pid, dirfd, &guest_path) {
            Ok(b) => b,
            Err(e) => {
                return seccomp::respond_errno(
                    state.listener_fd,
                    notif.id,
                    e.raw_os_error().unwrap_or(libc::EBADF),
                );
            }
        };
        let follow_last = (flags & libc::O_NOFOLLOW) == 0;
        match state.vfs.translate(&base_cwd, &guest_path, follow_last) {
            Ok(t) => (t.host_path, t.read_only),
            Err(e) => {
                return seccomp::respond_errno(
                    state.listener_fd,
                    notif.id,
                    e.raw_os_error().unwrap_or(libc::ENOENT),
                );
            }
        }
    };

    // Enforce read-only bind mounts.
    let accmode = flags & libc::O_ACCMODE;
    if read_only && (accmode != libc::O_RDONLY || (flags & (libc::O_CREAT | libc::O_TRUNC)) != 0) {
        return seccomp::respond_errno(state.listener_fd, notif.id, libc::EROFS);
    }

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    let want_cloexec = (flags & libc::O_CLOEXEC) != 0;
    // Always open with O_CLOEXEC in the supervisor to avoid leaking fds to future children.
    let sup_flags = flags | libc::O_CLOEXEC;

    let raw_fd: RawFd = unsafe { libc::openat(libc::AT_FDCWD, c_host.as_ptr(), sup_flags, mode as libc::c_uint) };
    if raw_fd < 0 {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::ENOENT);
        if state.verbose {
            eprintln!(
                "[openat] pid={} {:?} -> {} errno={}",
                notif.pid,
                guest_path,
                host_path.display(),
                errno
            );
        }
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
    }

    // SAFETY: `raw_fd >= 0` is a fresh fd owned by the supervisor.
    let owned = unsafe { OwnedFd::from_raw_fd(raw_fd) };
    let newfd_flags = if want_cloexec {
        libc::O_CLOEXEC as u32
    } else {
        0
    };

    let remote_fd = match seccomp::notif_addfd(state.listener_fd, notif.id, owned.as_raw_fd(), newfd_flags) {
        Ok(fd) => fd,
        Err(e) => {
            let errno = e.raw_os_error().unwrap_or(libc::EIO);
            return seccomp::respond_errno(state.listener_fd, notif.id, errno);
        }
    };

    if state.verbose {
        eprintln!(
            "[openat] pid={} {:?} -> {} (remote_fd={})",
            notif.pid,
            guest_path,
            host_path.display(),
            remote_fd
        );
    }

    seccomp::respond_value(state.listener_fd, notif.id, remote_fd as i64)
}
