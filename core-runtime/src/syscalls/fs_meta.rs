use std::ffi::CString;
use std::io;
use std::os::unix::ffi::OsStrExt;
use std::path::Path;

use crate::mem;
use crate::seccomp::{self, SeccompNotif};
use crate::syscalls::{SupervisorState, AT_EMPTY_PATH, AT_SYMLINK_NOFOLLOW};

/// Handle `newfstatat(dirfd, pathname, statbuf, flags)`.
pub fn handle_newfstatat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let statbuf_ptr = notif.data.args[2];
    let flags = notif.data.args[3] as i32;

    if (flags & AT_EMPTY_PATH) != 0 {
        let s = mem::read_c_string(notif.pid, path_ptr, 4).unwrap_or_default();
        if s.is_empty() {
            // Operating directly on an already-opened fd in the tracee.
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
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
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

    let c_host = match CString::new(host_path.as_os_str().as_bytes()) {
        Ok(c) => c,
        Err(_) => return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL),
    };

    // Kernel struct statx is 256 bytes across all Linux architectures.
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
        return seccomp::respond_errno(state.listener_fd, notif.id, errno);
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

/// Handle `chdir(path)` by updating the per-PID virtual working directory in the supervisor.
pub fn handle_chdir(state: &mut SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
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

    let base_cwd = state.cwd_for(notif.pid).to_string();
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
    seccomp::respond_value(state.listener_fd, notif.id, 0)
}

/// Handle `renameat2(olddirfd, oldpath, newdirfd, newpath, flags)`.
pub fn handle_renameat2(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let olddirfd = notif.data.args[0] as i32;
    let old_ptr = notif.data.args[1];
    let newdirfd = notif.data.args[2] as i32;
    let new_ptr = notif.data.args[3];
    let flags = notif.data.args[4] as u32;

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
            return seccomp::respond_value(state.listener_fd, notif.id, 0);
        }
    }
    seccomp::respond_errno(state.listener_fd, notif.id, errno)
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
    Ok(translated.host_path)
}
