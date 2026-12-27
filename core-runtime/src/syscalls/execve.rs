use std::io;
use std::path::Path;

use crate::mem;
use crate::seccomp::{self, SeccompNotif};
use crate::syscalls::SupervisorState;

/// Handle `execve(pathname, argv, envp)` and `execveat(dirfd, pathname, argv, envp, flags)`.
///
/// In Milestone 1:
/// - The initial launch from `RootlessBackend` directly invokes the guest ELF dynamic
///   linker (`<rootfs>/lib/ld-musl-*.so.1` or `ld-linux-*.so.1`) via a host path already
///   inside `rootfs`, which is validated and allowed via `SECCOMP_USER_NOTIF_FLAG_CONTINUE`.
/// - Nested `execve` calls using virtual guest paths (e.g. `/bin/ls` from a shell) are
///   intercepted and resolved in `vfs` here; because `seccomp_unotify` alone cannot rewrite
///   kernel `PT_INTERP` lookup or syscall register pointers without `ptrace`, Milestone 2
///   will pair this handler with a tiny libc-free (`no_std` PIC) `execve` interposer.
pub fn handle_execve(
    state: &SupervisorState,
    notif: &SeccompNotif,
    is_execveat: bool,
) -> io::Result<()> {
    let (dirfd, path_ptr) = if is_execveat {
        (notif.data.args[0] as i32, notif.data.args[1])
    } else {
        (libc::AT_FDCWD, notif.data.args[0])
    };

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

    // Bootstrap exec of `<rootfs>/lib/ld-*.so` or a static binary inside rootfs.
    let raw_path = Path::new(&guest_path);
    if state.vfs.is_inside_rootfs(raw_path) {
        if state.verbose {
            eprintln!(
                "[execve] pid={} allow in-rootfs exec: {}",
                notif.pid, guest_path
            );
        }
        return seccomp::respond_continue(state.listener_fd, notif.id);
    }

    // Translate virtual guest path inside rootfs and verify existence.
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

    match state.vfs.translate(&base_cwd, &guest_path, true) {
        Ok(translated) => {
            if !translated.host_path.is_file() {
                if state.verbose {
                    eprintln!(
                        "[execve] pid={} {:?} -> {} (ENOENT in rootfs)",
                        notif.pid,
                        guest_path,
                        translated.host_path.display()
                    );
                }
                return seccomp::respond_errno(state.listener_fd, notif.id, libc::ENOENT);
            }

            if state.verbose {
                eprintln!(
                    "[execve] pid={} intercepted virtual exec {:?} -> {} (note: nested PT_INTERP rewrite requires Milestone 2 interposer)",
                    notif.pid,
                    guest_path,
                    translated.host_path.display()
                );
            }
            // In Milestone 1, reject falling through to unvirtualized host binaries unless
            // the guest binary is already being launched via in-rootfs path.
            seccomp::respond_errno(state.listener_fd, notif.id, libc::ENOSYS)
        }
        Err(e) => seccomp::respond_errno(
            state.listener_fd,
            notif.id,
            e.raw_os_error().unwrap_or(libc::ENOENT),
        ),
    }
}
