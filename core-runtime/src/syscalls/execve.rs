use std::io;
use std::path::Path;

use crate::mem;
use crate::seccomp::{self, SeccompNotif};
use crate::syscalls::SupervisorState;

/// Handle `execve(pathname, argv, envp)` and `execveat(dirfd, pathname, argv, envp, flags)`.
///
/// Tracks the real virtual guest executable path in `state.exes` whenever `ld-linux` / `ld-musl`
/// launches a target binary inside `rootfs`, so `/proc/self/exe` always returns the virtual
/// guest binary (required by Firefox/XPCOM, PulseAudio, and GLib).
pub fn handle_execve(
    state: &SupervisorState,
    notif: &SeccompNotif,
    is_execveat: bool,
) -> io::Result<()> {
    let (dirfd, path_ptr, argv_ptr) = if is_execveat {
        (
            notif.data.args[0] as i32,
            notif.data.args[1],
            notif.data.args[2],
        )
    } else {
        (libc::AT_FDCWD, notif.data.args[0], notif.data.args[1])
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

    // In-rootfs exec (either the dynamic linker invoked by RootlessBackend / liblar_exec_shim.so
    // or a static binary inside rootfs). Record the real virtual executable path for /proc/self/exe.
    let raw_path = Path::new(&guest_path);
    if state.vfs.is_inside_rootfs(raw_path) {
        if let Some(vexe) = extract_virtual_exe(state, notif.pid, raw_path, argv_ptr) {
            state.set_exe(notif.pid, vexe);
        }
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
                    "[execve] pid={} unshimmed direct SYS_execve {:?} -> {}",
                    notif.pid,
                    guest_path,
                    translated.host_path.display()
                );
            }
            seccomp::respond_errno(state.listener_fd, notif.id, libc::ENOSYS)
        }
        Err(e) => seccomp::respond_errno(
            state.listener_fd,
            notif.id,
            e.raw_os_error().unwrap_or(libc::ENOENT),
        ),
    }
}

fn is_dynamic_loader(path: &Path) -> bool {
    path.file_name()
        .and_then(|n| n.to_str())
        .map(|s| s.starts_with("ld-linux") || s.starts_with("ld-musl"))
        .unwrap_or(false)
}

fn extract_virtual_exe(
    state: &SupervisorState,
    pid: u32,
    exec_host_path: &Path,
    argv_ptr: u64,
) -> Option<String> {
    if !is_dynamic_loader(exec_host_path) {
        return state.vfs.host_to_virtual(exec_host_path);
    }
    if argv_ptr == 0 {
        return None;
    }

    // Scan loader argv[1..] skipping `--argv0 <val>` and `--library-path <val>` to find `host_target`.
    let mut idx: u64 = 1;
    let mut skip_next = false;
    while idx < 16 {
        let arg_addr = mem::read_u64(pid, argv_ptr + idx * 8).ok()?;
        if arg_addr == 0 {
            break;
        }
        let arg = mem::read_c_string(pid, arg_addr, libc::PATH_MAX as usize).ok()?;
        idx += 1;
        if skip_next {
            skip_next = false;
            continue;
        }
        if arg == "--argv0" || arg == "--library-path" || arg == "--preload" || arg == "--inhibit-rpath" {
            skip_next = true;
            continue;
        }
        if arg.starts_with("--") {
            continue;
        }
        let target_path = Path::new(&arg);
        if let Some(vpath) = state.vfs.host_to_virtual(target_path) {
            return Some(vpath);
        }
        if arg.starts_with('/') {
            return Some(arg);
        }
        break;
    }
    None
}
