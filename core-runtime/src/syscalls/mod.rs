pub mod execve;
pub mod fs_meta;
pub mod openat;

use std::collections::{HashMap, HashSet};
use std::fs;
use std::io;
use std::os::fd::RawFd;
use std::path::PathBuf;
use std::sync::RwLock;

use crate::seccomp::{self, SeccompNotif};
use crate::vfs::Vfs;

pub const SYS_OPENAT2: i64 = 437;
pub const SYS_FACCESSAT2: i64 = 439;
pub const SYS_FCHMODAT2: i64 = 452;
pub const AT_EMPTY_PATH: i32 = 0x1000;
pub const AT_SYMLINK_NOFOLLOW: i32 = 0x0100;

/// `*at()` syscalls whose `args[0]` is a `dirfd` and therefore support the zero-trap
/// `LAR_BYPASS_DIRFD` userspace fast path in `liblar_exec_shim.so`.
pub fn dirfd_at_syscalls() -> Vec<i64> {
    vec![
        libc::SYS_openat,
        libc::SYS_newfstatat,
        libc::SYS_statx,
        libc::SYS_readlinkat,
        libc::SYS_faccessat,
        SYS_FACCESSAT2,
        libc::SYS_mkdirat,
        libc::SYS_unlinkat,
        libc::SYS_fchmodat,
        libc::SYS_utimensat,
    ]
}

/// Non-`dirfd` (or special) intercepted syscalls always handled by the supervisor.
pub fn other_intercepted_syscalls() -> Vec<i64> {
    #[allow(unused_mut)]
    let mut list = vec![
        SYS_OPENAT2,
        libc::SYS_fstat,
        libc::SYS_statfs,
        libc::SYS_chdir,
        libc::SYS_fchdir,
        libc::SYS_getcwd,
        libc::SYS_renameat,
        libc::SYS_renameat2,
        libc::SYS_symlinkat,
        libc::SYS_linkat,
        libc::SYS_mknodat,
        libc::SYS_truncate,
        SYS_FCHMODAT2,
        libc::SYS_fchownat,
        libc::SYS_fchown,
        libc::SYS_getuid,
        libc::SYS_geteuid,
        libc::SYS_getgid,
        libc::SYS_getegid,
        libc::SYS_getresuid,
        libc::SYS_getresgid,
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

/// List of all syscalls intercepted by the `seccomp_unotify` BPF filter on the current arch.
pub fn intercepted_syscalls() -> Vec<i64> {
    let mut all = dirfd_at_syscalls();
    all.extend(other_intercepted_syscalls());
    all
}

pub struct SupervisorState {
    pub listener_fd: RawFd,
    pub vfs: Vfs,
    pub default_cwd: String,
    pub host_uid: u32,
    pub host_gid: u32,
    cwds: RwLock<HashMap<u32, String>>,
    exes: RwLock<HashMap<u32, String>>,
    pid_to_tgid: RwLock<HashMap<u32, u32>>,
    /// Tracks host paths that received a symlink fallback in `handle_linkat` (Android SELinux
    /// denies hardlinks on `app_data_file`), so `stat`/`statx` reports `st_nlink >= 2`
    /// (required by shadow-utils `groupadd`/`useradd` lock-file checks).
    emulated_hardlinks: RwLock<HashSet<PathBuf>>,
    pub verbose: bool,
}

impl SupervisorState {
    pub fn new(listener_fd: RawFd, vfs: Vfs, initial_cwd: String, verbose: bool) -> Self {
        let host_uid = unsafe { libc::getuid() };
        let host_gid = unsafe { libc::getgid() };
        Self {
            listener_fd,
            vfs,
            default_cwd: initial_cwd,
            host_uid,
            host_gid,
            cwds: RwLock::new(HashMap::with_capacity(64)),
            exes: RwLock::new(HashMap::with_capacity(64)),
            pid_to_tgid: RwLock::new(HashMap::with_capacity(128)),
            emulated_hardlinks: RwLock::new(HashSet::new()),
            verbose,
        }
    }

    pub fn mark_emulated_hardlink(&self, host_path: PathBuf) {
        if let Ok(mut set) = self.emulated_hardlinks.write() {
            set.insert(host_path);
        }
    }

    pub fn unmark_emulated_hardlink(&self, host_path: &std::path::Path) {
        if let Ok(mut set) = self.emulated_hardlinks.write() {
            set.remove(host_path);
        }
    }

    pub fn is_emulated_hardlink(&self, host_path: &std::path::Path) -> bool {
        self.emulated_hardlinks
            .read()
            .map(|s| s.contains(host_path))
            .unwrap_or(false)
    }

    pub fn all_tgids(&self) -> Vec<u32> {
        let mut out = HashSet::new();
        if let Ok(map) = self.pid_to_tgid.read() {
            for &t in map.values() {
                out.insert(t);
            }
        }
        if let Ok(map) = self.exes.read() {
            for &t in map.keys() {
                out.insert(t);
            }
        }
        out.into_iter().collect()
    }

    /// Resolve a Linux thread TID to its process TGID, lazily inheriting CWD and
    /// virtual `/proc/self/exe` from PPid when a forked child makes its first syscall.
    pub fn tgid_for(&self, pid: u32) -> u32 {
        if let Ok(map) = self.pid_to_tgid.read() {
            if let Some(&tgid) = map.get(&pid) {
                return tgid;
            }
        }

        let (tgid, ppid) = read_tgid_and_ppid(pid).unwrap_or((pid, 0));

        if ppid != 0 && ppid != tgid {
            let parent_tgid = {
                let map = self.pid_to_tgid.read().ok();
                map.and_then(|m| m.get(&ppid).copied()).unwrap_or(ppid)
            };
            if let Ok(mut cwds) = self.cwds.write() {
                if !cwds.contains_key(&tgid) {
                    if let Some(pcwd) = cwds.get(&parent_tgid).cloned() {
                        cwds.insert(tgid, pcwd);
                    }
                }
            }
            if let Ok(mut exes) = self.exes.write() {
                if !exes.contains_key(&tgid) {
                    if let Some(pexe) = exes.get(&parent_tgid).cloned() {
                        exes.insert(tgid, pexe);
                    }
                }
            }
        }

        if let Ok(mut map) = self.pid_to_tgid.write() {
            if map.len() > 4096 {
                map.clear();
            }
            map.insert(pid, tgid);
        }
        tgid
    }

    pub fn cwd_for(&self, pid: u32) -> String {
        let tgid = self.tgid_for(pid);
        if let Ok(cwds) = self.cwds.read() {
            if let Some(cwd) = cwds.get(&tgid) {
                return cwd.clone();
            }
        }
        self.default_cwd.clone()
    }

    pub fn set_cwd(&self, pid: u32, vpath: String) {
        let tgid = self.tgid_for(pid);
        if let Ok(mut cwds) = self.cwds.write() {
            cwds.insert(tgid, vpath);
        }
    }

    pub fn exe_for(&self, pid: u32) -> Option<String> {
        let tgid = self.tgid_for(pid);
        self.exes.read().ok()?.get(&tgid).cloned()
    }

    pub fn set_exe(&self, pid: u32, vpath: String) {
        let tgid = self.tgid_for(pid);
        if let Ok(mut exes) = self.exes.write() {
            exes.insert(tgid, vpath);
        }
    }

    /// If `guest_path` refers to `/proc/self/exe`, `/proc/thread-self/exe`, or `/proc/<pid>/exe`,
    /// return the tracked virtual guest executable path (so Firefox/XPCOM/etc. never see `ld-linux`).
    pub fn resolve_proc_exe_target(&self, caller_pid: u32, guest_path: &str) -> Option<String> {
        if guest_path == "/proc/self/exe" || guest_path == "/proc/thread-self/exe" {
            return self.exe_for(caller_pid);
        }
        if let Some(rest) = guest_path.strip_prefix("/proc/") {
            if let Some(pid_str) = rest.strip_suffix("/exe") {
                if let Ok(target_pid) = pid_str.parse::<u32>() {
                    return self.exe_for(target_pid);
                }
            }
        }
        None
    }

    /// Rewrite `/proc/self/...`, `/proc/thread-self/...`, and `/dev/fd|stdin|stdout|stderr`
    /// to `/proc/<tracee_pid>/...` so supervisor syscalls operate on the guest tracee instead
    /// of the supervisor process itself (critical for systemd O_PATH reopen, bash <(...), Firefox).
    pub fn rewrite_proc_self(&self, pid: u32, path: PathBuf) -> PathBuf {
        let Some(s) = path.to_str() else {
            return path;
        };
        if s == "/proc/self" || s == "/proc/thread-self" {
            return PathBuf::from(format!("/proc/{pid}"));
        }
        if let Some(rest) = s.strip_prefix("/proc/self/") {
            return PathBuf::from(format!("/proc/{pid}/{rest}"));
        }
        if let Some(rest) = s.strip_prefix("/proc/thread-self/") {
            return PathBuf::from(format!("/proc/{pid}/{rest}"));
        }
        if s == "/dev/fd" {
            return PathBuf::from(format!("/proc/{pid}/fd"));
        }
        if let Some(rest) = s.strip_prefix("/dev/fd/") {
            return PathBuf::from(format!("/proc/{pid}/fd/{rest}"));
        }
        if s == "/dev/stdin" {
            return PathBuf::from(format!("/proc/{pid}/fd/0"));
        }
        if s == "/dev/stdout" {
            return PathBuf::from(format!("/proc/{pid}/fd/1"));
        }
        if s == "/dev/stderr" {
            return PathBuf::from(format!("/proc/{pid}/fd/2"));
        }
        path
    }

    /// Determine the virtual base directory for a `*at` syscall's `dirfd`.
    pub fn resolve_dirfd_base(&self, pid: u32, dirfd: i32, path: &str) -> io::Result<String> {
        if path.starts_with('/') {
            return Ok("/".to_string());
        }
        if dirfd == libc::AT_FDCWD {
            return Ok(self.cwd_for(pid));
        }

        let proc_fd = PathBuf::from(format!("/proc/{pid}/fd/{dirfd}"));
        let host_dir = fs::read_link(&proc_fd)?;
        if let Some(vdir) = self.vfs.host_to_virtual(&host_dir) {
            Ok(vdir)
        } else {
            Ok(host_dir.to_string_lossy().into_owned())
        }
    }

    pub fn dispatch(&self, notif: &SeccompNotif) {
        let nr = notif.data.nr as i64;
        let result = match nr {
            libc::SYS_openat => openat::handle_openat(self, notif),
            SYS_OPENAT2 => openat::handle_openat2(self, notif),
            libc::SYS_fstat => fs_meta::handle_fstat(self, notif),
            libc::SYS_newfstatat => fs_meta::handle_newfstatat(self, notif),
            libc::SYS_statx => fs_meta::handle_statx(self, notif),
            libc::SYS_statfs => fs_meta::handle_statfs(self, notif),
            libc::SYS_readlinkat => fs_meta::handle_readlinkat(self, notif),
            libc::SYS_faccessat | SYS_FACCESSAT2 => fs_meta::handle_faccessat(self, notif),
            libc::SYS_chdir => fs_meta::handle_chdir(self, notif),
            libc::SYS_fchdir => fs_meta::handle_fchdir(self, notif),
            libc::SYS_getcwd => fs_meta::handle_getcwd(self, notif),
            libc::SYS_mkdirat => fs_meta::handle_mkdirat(self, notif),
            libc::SYS_unlinkat => fs_meta::handle_unlinkat(self, notif),
            libc::SYS_renameat | libc::SYS_renameat2 => fs_meta::handle_renameat2(self, notif),
            libc::SYS_symlinkat => fs_meta::handle_symlinkat(self, notif),
            libc::SYS_linkat => fs_meta::handle_linkat(self, notif),
            libc::SYS_mknodat => fs_meta::handle_mknodat(self, notif),
            libc::SYS_truncate => fs_meta::handle_truncate(self, notif),
            libc::SYS_fchmodat => fs_meta::handle_fchmodat(self, notif),
            SYS_FCHMODAT2 => seccomp::respond_errno(self.listener_fd, notif.id, libc::ENOSYS),
            libc::SYS_fchownat => fs_meta::handle_fchownat(self, notif),
            libc::SYS_fchown => seccomp::respond_value(self.listener_fd, notif.id, 0),
            libc::SYS_utimensat => fs_meta::handle_utimensat(self, notif),
            // Virtual root identity so apt-get, dpkg, foot, pulseaudio, and dbus see UID/GID 0.
            libc::SYS_getuid | libc::SYS_geteuid | libc::SYS_getgid | libc::SYS_getegid => {
                seccomp::respond_value(self.listener_fd, notif.id, 0)
            }
            libc::SYS_getresuid | libc::SYS_getresgid => fs_meta::handle_getres_id(self, notif),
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

fn read_tgid_and_ppid(pid: u32) -> Option<(u32, u32)> {
    let text = fs::read_to_string(format!("/proc/{pid}/status")).ok()?;
    let mut tgid = pid;
    let mut ppid = 0u32;
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix("Tgid:") {
            if let Ok(v) = rest.trim().parse::<u32>() {
                tgid = v;
            }
        } else if let Some(rest) = line.strip_prefix("PPid:") {
            if let Ok(v) = rest.trim().parse::<u32>() {
                ppid = v;
            }
        }
    }
    Some((tgid, ppid))
}
