use std::ffi::CString;
use std::io;
use std::os::fd::AsRawFd;
use std::os::unix::ffi::OsStrExt;
use std::path::PathBuf;

use crate::backend::root::build_default_env;
use crate::backend::{decode_wait_status, ContainerBackend};
use crate::elf;
use crate::seccomp;
use crate::syscalls::{self, SupervisorState};
use crate::vfs::Vfs;
use crate::{BindMount, RuntimeConfig, RuntimeError};

const VIRTUAL_SHIM_PATH: &str = "/.lar/liblar_exec_shim.so";

pub struct RootlessBackend;

impl ContainerBackend for RootlessBackend {
    fn name(&self) -> &'static str {
        "rootless"
    }

    fn run(&self, config: &RuntimeConfig) -> Result<i32, RuntimeError> {
        // Verify kernel seccomp_unotify support before doing any work.
        let sizes = seccomp::query_notif_sizes().map_err(|err| RuntimeError::Syscall {
            context: "seccomp(SECCOMP_GET_NOTIF_SIZES) - kernel may lack seccomp_unotify support",
            err,
        })?;
        if config.verbose {
            eprintln!(
                "[rootless] kernel seccomp_unotify sizes: notif={} resp={} data={}",
                sizes.seccomp_notif, sizes.seccomp_notif_resp, sizes.seccomp_data
            );
        }

        let mut binds = config.binds.clone();
        let shim_path = resolve_exec_shim(config.exec_shim.as_ref());
        if let Some(ref host_shim) = shim_path {
            binds.push(BindMount {
                host: host_shim.clone(),
                guest: VIRTUAL_SHIM_PATH.to_string(),
                read_only: true,
            });
        }

        let vfs = Vfs::new(&config.rootfs, binds)?;
        let launch = elf::prepare_launch(&vfs, &config.cwd, &config.command)?;

        let mut env_pairs = config.env.clone();
        if let Some(ref host_shim) = shim_path {
            if config.verbose {
                eprintln!(
                    "[rootless] exec-shim enabled: {} -> {}",
                    host_shim.display(),
                    VIRTUAL_SHIM_PATH
                );
            }
            let libpath = elf::build_guest_library_path(&vfs);
            env_pairs.push((
                "LAR_ROOTFS".to_string(),
                vfs.rootfs().to_string_lossy().into_owned(),
            ));
            if !libpath.is_empty() {
                env_pairs.push(("LAR_LIBPATH".to_string(), libpath));
            }
            if let Some(existing) = env_pairs.iter_mut().find(|(k, _)| k == "LD_PRELOAD") {
                if !existing.1.contains(VIRTUAL_SHIM_PATH) {
                    existing.1 = format!("{VIRTUAL_SHIM_PATH}:{}", existing.1);
                }
            } else {
                env_pairs.push(("LD_PRELOAD".to_string(), VIRTUAL_SHIM_PATH.to_string()));
            }
        }

        if config.verbose {
            eprintln!(
                "[rootless] launch guest={} exec={} interp={:?} argv={:?}",
                launch.guest_binary,
                launch.exec_host_path.display(),
                launch.interp_virtual,
                launch.argv
            );
        }

        // Pre-allocate all CStrings and pointer tables BEFORE fork() so the child
        // performs zero heap allocations after installing the seccomp filter.
        let c_exec = CString::new(launch.exec_host_path.as_os_str().as_bytes())
            .map_err(|_| RuntimeError::InvalidConfig("exec path contains NUL".to_string()))?;
        let c_argv: Vec<CString> = launch
            .argv
            .iter()
            .map(|s| {
                CString::new(s.as_bytes())
                    .map_err(|_| RuntimeError::InvalidConfig("argv contains NUL".to_string()))
            })
            .collect::<Result<_, _>>()?;
        let c_env = build_default_env(&env_pairs)?;

        let mut argv_ptrs: Vec<*const libc::c_char> = c_argv.iter().map(|s| s.as_ptr()).collect();
        argv_ptrs.push(std::ptr::null());
        let mut envp_ptrs: Vec<*const libc::c_char> = c_env.iter().map(|s| s.as_ptr()).collect();
        envp_ptrs.push(std::ptr::null());

        let intercepted = syscalls::intercepted_syscalls();
        let bpf_filter = seccomp::build_filter(&intercepted);
        let (parent_sock, child_sock) = seccomp::create_socketpair()?;

        let pid = unsafe { libc::fork() };
        if pid < 0 {
            return Err(RuntimeError::Syscall {
                context: "fork",
                err: io::Error::last_os_error(),
            });
        }

        if pid == 0 {
            // Child process: install pre-built seccomp_unotify filter with zero heap
            // allocations and use raw syscalls until execve so Android Bionic wrappers
            // (e.g. fdsan / property / allocator hooks) cannot trigger intercepted syscalls
            // before the supervisor receives the listener fd.
            let child_sock_fd = child_sock.as_raw_fd();
            drop(parent_sock);

            let listener_fd = match seccomp::install_prebuilt_unotify_filter(&bpf_filter) {
                Ok(fd) => fd,
                Err(_) => unsafe { libc::_exit(126) },
            };
            let listener_raw = listener_fd.as_raw_fd();

            if seccomp::send_fd(child_sock_fd, listener_raw).is_err() {
                unsafe { libc::_exit(125) };
            }
            // Close our copy of the listener fd via raw SYS_close (bypassing Bionic fdsan).
            std::mem::forget(listener_fd);
            unsafe { libc::syscall(libc::SYS_close, listener_raw) };

            let mut ack = [0u8; 1];
            let r = unsafe {
                libc::syscall(
                    libc::SYS_read,
                    child_sock_fd,
                    ack.as_mut_ptr() as *mut libc::c_void,
                    1usize,
                )
            };
            if r != 1 {
                unsafe { libc::_exit(124) };
            }

            std::mem::forget(child_sock);
            unsafe { libc::syscall(libc::SYS_close, child_sock_fd) };

            unsafe {
                libc::syscall(
                    libc::SYS_execve,
                    c_exec.as_ptr(),
                    argv_ptrs.as_ptr(),
                    envp_ptrs.as_ptr(),
                );
                libc::_exit(127);
            }
        }

        // Parent process: seccomp_unotify supervisor.
        drop(child_sock);

        let listener_fd = seccomp::recv_fd(parent_sock.as_raw_fd()).map_err(|err| {
            // Reap child on handshake failure to avoid leaving a zombie.
            let mut st = 0;
            unsafe { libc::waitpid(pid, &mut st, 0) };
            RuntimeError::Syscall {
                context: "recv seccomp listener fd from child",
                err,
            }
        })?;

        seccomp::write_ack(&parent_sock)?;
        drop(parent_sock);

        let mut state = SupervisorState::new(
            listener_fd.as_raw_fd(),
            vfs,
            config.cwd.clone(),
            config.verbose,
        );

        let mut child_status: Option<libc::c_int> = None;

        loop {
            let mut pfd = libc::pollfd {
                fd: listener_fd.as_raw_fd(),
                events: libc::POLLIN,
                revents: 0,
            };

            let ready = unsafe { libc::poll(&mut pfd as *mut libc::pollfd, 1, 100) };
            if ready < 0 {
                let err = io::Error::last_os_error();
                if err.raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                break;
            }

            if ready > 0 {
                if (pfd.revents & libc::POLLIN) != 0 {
                    match seccomp::notif_recv(listener_fd.as_raw_fd()) {
                        Ok(notif) => state.dispatch(&notif),
                        Err(e) if e.raw_os_error() == Some(libc::EINTR) => continue,
                        Err(e) if e.raw_os_error() == Some(libc::ENOENT) => {
                            // Notification vanished because the tracee exited or received a signal.
                            continue;
                        }
                        Err(_) => break,
                    }
                }
                if (pfd.revents & (libc::POLLHUP | libc::POLLERR | libc::POLLNVAL)) != 0 {
                    break;
                }
            }

            if child_status.is_none() {
                let mut st: libc::c_int = 0;
                let w = unsafe { libc::waitpid(pid, &mut st, libc::WNOHANG) };
                if w == pid {
                    child_status = Some(st);
                    // Continue polling briefly until POLLHUP in case child spawned grandchildren.
                }
            }
        }

        drop(listener_fd);

        let final_status = match child_status {
            Some(st) => st,
            None => {
                let mut st: libc::c_int = 0;
                loop {
                    let w = unsafe { libc::waitpid(pid, &mut st, 0) };
                    if w < 0 {
                        let err = io::Error::last_os_error();
                        if err.raw_os_error() == Some(libc::EINTR) {
                            continue;
                        }
                        return Err(RuntimeError::Syscall {
                            context: "waitpid",
                            err,
                        });
                    }
                    break;
                }
                st
            }
        };

        Ok(decode_wait_status(final_status))
    }
}

fn resolve_exec_shim(explicit: Option<&PathBuf>) -> Option<PathBuf> {
    if let Some(p) = explicit {
        if p.is_file() {
            return Some(p.clone());
        }
        return None;
    }
    let exe = std::env::current_exe().ok()?;
    let sibling = exe.parent()?.join("liblar_exec_shim.so");
    if sibling.is_file() {
        Some(sibling)
    } else {
        None
    }
}
