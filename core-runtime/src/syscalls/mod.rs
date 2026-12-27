pub mod execve;
pub mod fs_meta;
pub mod openat;

use std::collections::HashMap;
use std::fs;
use std::io;
use std::os::fd::RawFd;
use std::path::PathBuf;

use crate::seccomp::{self, SeccompNotif};
use crate::vfs::Vfs;

pub const SYS_OPENAT2: i64 = 437;
pub const SYS_FACCESSAT2: i64 = 439;
pub const SYS_FCHMODAT2: i64 = 452;
pub const AT_EMPTY_PATH: i32 = 0x1000;
pub const AT_SYMLINK_NOFOLLOW: i32 = 0x0100;

/// List of syscalls intercepted by the `seccomp_unotify` BPF filter on the current arch.
pub fn intercepted_syscalls() -> Vec<i64> {
    #[allow(unused_mut)]
    let mut list = vec![
        libc::SYS_openat,
        SYS_OPENAT2,
        libc::SYS_newfstatat,
        libc::SYS_statx,
        libc::SYS_readlinkat,
        libc::SYS_faccessat,
        SYS_FACCESSAT2,
        libc::SYS_chdir,
        libc::SYS_getcwd,
        libc::SYS_mkdirat,
        libc::SYS_unlinkat,
        libc::SYS_renameat2,
        libc::SYS_symlinkat,
        libc::SYS_linkat,
        libc::SYS_fchmodat,
        SYS_FCHMODAT2,
        libc::SYS_fchownat,
        libc::SYS_fchown,
        libc::SYS_utimensat,
        libc::SYS_execve,
        libc::SYS_execveat,
    ];

    #[cfg(target_arch = "x86_64")]
    {
        list.extend_from_slice(&[
            libc::SYS_open,
            libc::SYS_stat,
            libc::SYS_lstat,
            libc::SYS_access,
            libc::SYS_readlink,
        ]);
    }

    list
}

pub struct SupervisorState {
    pub listener_fd: RawFd,
    pub vfs: Vfs,
    pub default_cwd: String,
    pub cwds: HashMap<u32, String>,
    pub verbose: bool,
}

impl SupervisorState {
    pub fn new(listener_fd: RawFd, vfs: Vfs, initial_cwd: String, verbose: bool) -> Self {
        Self {
            listener_fd,
            vfs,
            default_cwd: initial_cwd,
            cwds: HashMap::new(),
            verbose,
        }
    }

    pub fn cwd_for(&self, pid: u32) -> &str {
        self.cwds
            .get(&pid)
            .map(String::as_str)
            .unwrap_or(&self.default_cwd)
    }

    pub fn set_cwd(&mut self, pid: u32, vpath: String) {
        self.cwds.insert(pid, vpath);
    }

    /// Determine the virtual base directory for a `*at` syscall's `dirfd`.
    pub fn resolve_dirfd_base(&self, pid: u32, dirfd: i32, path: &str) -> io::Result<String> {
        if path.starts_with('/') {
            return Ok("/".to_string());
        }
        if dirfd == libc::AT_FDCWD {
            return Ok(self.cwd_for(pid).to_string());
        }

        let proc_fd = PathBuf::from(format!("/proc/{pid}/fd/{dirfd}"));
        let host_dir = fs::read_link(&proc_fd)?;
        if let Some(vdir) = self.vfs.host_to_virtual(&host_dir) {
            Ok(vdir)
        } else {
            Ok(host_dir.to_string_lossy().into_owned())
        }
    }

    pub fn dispatch(&mut self, notif: &SeccompNotif) {
        let nr = notif.data.nr as i64;
        let result = match nr {
            libc::SYS_openat => openat::handle_openat(self, notif),
            // Force glibc/musl/apps to cleanly fall back to our openat handler.
            SYS_OPENAT2 => seccomp::respond_errno(self.listener_fd, notif.id, libc::ENOSYS),
            libc::SYS_newfstatat => fs_meta::handle_newfstatat(self, notif),
            libc::SYS_statx => fs_meta::handle_statx(self, notif),
            libc::SYS_readlinkat => fs_meta::handle_readlinkat(self, notif),
            libc::SYS_faccessat | SYS_FACCESSAT2 => fs_meta::handle_faccessat(self, notif),
            libc::SYS_chdir => fs_meta::handle_chdir(self, notif),
            libc::SYS_getcwd => fs_meta::handle_getcwd(self, notif),
            libc::SYS_mkdirat => fs_meta::handle_mkdirat(self, notif),
            libc::SYS_unlinkat => fs_meta::handle_unlinkat(self, notif),
            libc::SYS_renameat2 => fs_meta::handle_renameat2(self, notif),
            libc::SYS_symlinkat => fs_meta::handle_symlinkat(self, notif),
            libc::SYS_linkat => fs_meta::handle_linkat(self, notif),
            libc::SYS_fchmodat => fs_meta::handle_fchmodat(self, notif),
            SYS_FCHMODAT2 => seccomp::respond_errno(self.listener_fd, notif.id, libc::ENOSYS),
            libc::SYS_fchownat => fs_meta::handle_fchownat(self, notif),
            libc::SYS_fchown => seccomp::respond_value(self.listener_fd, notif.id, 0),
            libc::SYS_utimensat => fs_meta::handle_utimensat(self, notif),
            libc::SYS_execve => execve::handle_execve(self, notif, false),
            libc::SYS_execveat => execve::handle_execve(self, notif, true),

            #[cfg(target_arch = "x86_64")]
            libc::SYS_open => openat::handle_open(self, notif),
            #[cfg(target_arch = "x86_64")]
            libc::SYS_stat => fs_meta::handle_legacy_stat(self, notif, false),
            #[cfg(target_arch = "x86_64")]
            libc::SYS_lstat => fs_meta::handle_legacy_stat(self, notif, true),
            #[cfg(target_arch = "x86_64")]
            libc::SYS_access => fs_meta::handle_legacy_access(self, notif),
            #[cfg(target_arch = "x86_64")]
            libc::SYS_readlink => fs_meta::handle_legacy_readlink(self, notif),

            _ => seccomp::respond_continue(self.listener_fd, notif.id),
        };

        if let Err(err) = result {
            // ENOENT on notif_send means the tracee was killed or interrupted mid-syscall.
            if self.verbose && err.raw_os_error() != Some(libc::ENOENT) {
                eprintln!(
                    "[supervisor] pid={} nr={} response error: {}",
                    notif.pid, notif.data.nr, err
                );
            }
        }
    }
}
