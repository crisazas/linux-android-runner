use std::ffi::CString;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::ffi::OsStrExt;

use crate::mem;
use crate::seccomp::{self, SeccompNotif};
use crate::syscalls::SupervisorState;

/// Handle `openat(dirfd, pathname, flags, mode)` using atomic `SECCOMP_ADDFD_FLAG_SEND`.
pub fn handle_openat(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let flags = notif.data.args[2] as i32;
    let mode = notif.data.args[3] as libc::mode_t;
    open_impl(state, notif, dirfd, path_ptr, flags, mode)
}

/// Handle `openat2(dirfd, pathname, how, size)` (used heavily by systemd 255+ / glibc / Rust).
pub fn handle_openat2(state: &SupervisorState, notif: &SeccompNotif) -> io::Result<()> {
    let dirfd = notif.data.args[0] as i32;
    let path_ptr = notif.data.args[1];
    let how_ptr = notif.data.args[2];
    let size = notif.data.args[3] as usize;
    if size < 24 {
        return seccomp::respond_errno(state.listener_fd, notif.id, libc::EINVAL);
    }
    let mut raw = [0u8; 24];
    if let Err(e) = mem::read_remote_bytes(notif.pid, how_ptr as usize, &mut raw) {
        return seccomp::respond_errno(
            state.listener_fd,
            notif.id,
            e.raw_os_error().unwrap_or(libc::EFAULT),
        );
    }
    let flags = u64::from_ne_bytes(raw[0..8].try_into().unwrap()) as i32;
    let mode = u64::from_ne_bytes(raw[8..16].try_into().unwrap()) as libc::mode_t;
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

    // Redirect `/proc/self/exe` (and `/proc/<pid>/exe`) opens to the virtual guest binary.
    let (host_path, read_only, is_passthrough) =
        if let Some(vexe) = state.resolve_proc_exe_target(notif.pid, &guest_path) {
            match state.vfs.translate("/", &vexe, true) {
                Ok(t) => (t.host_path, t.read_only, false),
                Err(e) => {
                    return seccomp::respond_errno(
                        state.listener_fd,
                        notif.id,
                        e.raw_os_error().unwrap_or(libc::ENOENT),
                    );
                }
            }
        } else {
            let raw_as_path = std::path::Path::new(&guest_path);
            if state.vfs.is_inside_rootfs(raw_as_path) {
                // Direct in-rootfs open (e.g. ld-linux loading .so files from --library-path):
                // if the path lies strictly inside rootfs (not a read-only bind), isn't our
                // virtual DRM node, and isn't an absolute symlink, let the kernel open it
                // natively via respond_continue (zero supervisor open/ADDFD/close overhead!).
                if raw_as_path.starts_with(state.vfs.rootfs())
                    && raw_as_path.file_name().and_then(|n| n.to_str()) != Some(".lar_vpu_renderD128")
                {
                    match state.vfs.probe_direct_open(raw_as_path) {
                        crate::vfs::DirectOpenProbe::RegularOrRelSymlink => {
                            return seccomp::respond_continue(state.listener_fd, notif.id);
                        }
                        crate::vfs::DirectOpenProbe::NotFound if (flags & libc::O_CREAT) == 0 => {
                            return seccomp::respond_errno(state.listener_fd, notif.id, libc::ENOENT);
                        }
                        crate::vfs::DirectOpenProbe::NotFound => {
                            return seccomp::respond_continue(state.listener_fd, notif.id);
                        }
                        crate::vfs::DirectOpenProbe::AbsSymlink => {}
                    }
                }
                (raw_as_path.to_path_buf(), false, false)
            } else {
                let base_cwd = match state.resolve_dirfd_base(notif.pid, dirfd, &guest_path) {
                    Ok(b) => b,
                    Err(e) => {
                        if state.verbose {
                            eprintln!(
                                "[openat] pid={} dirfd={} {:?} resolve_dirfd_base failed: {}",
                                notif.pid, dirfd, guest_path, e
                            );
                        }
                        return seccomp::respond_errno(
                            state.listener_fd,
                            notif.id,
                            e.raw_os_error().unwrap_or(libc::EBADF),
                        );
                    }
                };
                let follow_last = (flags & libc::O_NOFOLLOW) == 0;
                match state.vfs.translate(&base_cwd, &guest_path, follow_last) {
                    Ok(t) => (t.host_path, t.read_only, t.is_passthrough),
                    Err(e) => {
                        return seccomp::respond_errno(
                            state.listener_fd,
                            notif.id,
                            e.raw_os_error().unwrap_or(libc::ENOENT),
                        );
                    }
                }
            }
        };

    // Fast-path native passthrough for kernel virtual filesystems and device nodes
    // (`/dev/ptmx`, `/dev/pts/*`, `/dev/tty`, `/dev/kgsl-3d0`, `/dev/dma_heap/*`, `/proc/*`, `/sys/*`).
    // Letting the tracee execute `openat` directly preserves controlling-TTY ownership (PTYs),
    // `/proc/self/*` semantics, and eliminates supervisor round-trips on GPU/DMA-BUF opens.
    // Exception: `/dev/dri/renderD128` stays supervised so we can provide a virtual DRM render
    // node handle for VA-API `AMediaCodec` VPU decoding when Android SELinux denies `/dev/dri/*`.
    if is_passthrough
        && !read_only
        && guest_path.starts_with('/')
        && guest_path != "/dev/dri/renderD128"
        && host_path == std::path::Path::new(&guest_path)
    {
        return seccomp::respond_continue(state.listener_fd, notif.id);
    }

    let host_path = state.rewrite_proc_self(notif.pid, host_path);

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
    // Linux kernel seccomp_notify_addfd() uses fget() (not fget_raw()), which rejects
    // O_PATH file descriptors with EBADF. Replace O_PATH with O_RDONLY so systemd/glibc
    // directory/file opens install cleanly via NOTIF_ADDFD and still work with *at()/fstat().
    let sup_flags = if (flags & libc::O_PATH) != 0 {
        (flags & !(libc::O_PATH | libc::O_NOFOLLOW)) | libc::O_RDONLY | libc::O_CLOEXEC
    } else {
        flags | libc::O_CLOEXEC
    };

    let mut raw_fd: RawFd = unsafe {
        libc::openat(
            libc::AT_FDCWD,
            c_host.as_ptr(),
            sup_flags,
            mode as libc::c_uint,
        )
    };
    if raw_fd < 0 && guest_path == "/dev/dri/renderD128" {
        let errno = io::Error::last_os_error()
            .raw_os_error()
            .unwrap_or(libc::ENOENT);
        if errno == libc::EACCES || errno == libc::ENOENT || errno == libc::EPERM {
            // Provide a virtual DRM renderD128 handle inside rootfs so libva-drm (`mpv`, `ffmpeg`,
            // `vainfo`) can initialize `LIBVA_DRIVER_NAME=lar` (AMediaCodec hardware VPU) even when
            // Android SELinux denies `/dev/dri/renderD128` in Rootless Mode.
            let vdrm = state.vfs.rootfs().join(".lar_vpu_renderD128");
            if !vdrm.exists() {
                let _ = std::fs::write(&vdrm, b"");
            }
            if let Ok(c_vdrm) = CString::new(vdrm.as_os_str().as_bytes()) {
                raw_fd = unsafe {
                    libc::openat(
                        libc::AT_FDCWD,
                        c_vdrm.as_ptr(),
                        libc::O_RDONLY | libc::O_CLOEXEC,
                        0,
                    )
                };
            }
        }
    }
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

    // Single atomic ioctl installs the fd and completes the syscall (Linux 5.14+).
    match seccomp::notif_addfd_send(state.listener_fd, notif.id, owned.as_raw_fd(), newfd_flags) {
        Ok(remote_fd) => {
            if state.verbose {
                eprintln!(
                    "[openat] pid={} {:?} -> {} (remote_fd={})",
                    notif.pid,
                    guest_path,
                    host_path.display(),
                    remote_fd
                );
            }
            Ok(())
        }
        Err(e) => {
            let errno = e.raw_os_error().unwrap_or(libc::EIO);
            if errno == libc::ENOENT {
                Ok(())
            } else {
                seccomp::respond_errno(state.listener_fd, notif.id, errno)
            }
        }
    }
}
