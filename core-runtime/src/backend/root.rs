use std::ffi::CString;
use std::fs::{self, OpenOptions};
use std::io;
use std::os::unix::ffi::OsStrExt;
use std::path::Path;
use std::sync::atomic::{AtomicI32, Ordering};

use crate::backend::{decode_wait_status, is_effective_root, ContainerBackend};
use crate::wayland_relay::BoundWaylandProxy;
use crate::{BindMount, RuntimeConfig, RuntimeError};

static ACTIVE_CHILD_PID: AtomicI32 = AtomicI32::new(0);

extern "C" fn forward_termination_signal(sig: libc::c_int) {
    let child = ACTIVE_CHILD_PID.load(Ordering::Relaxed);
    if child > 0 {
        unsafe {
            // Signal the entire guest process group so child shells/workers exit cleanly.
            libc::kill(-child, sig);
            libc::kill(child, sig);
        }
    }
}

pub struct RootBackend;

impl ContainerBackend for RootBackend {
    fn name(&self) -> &'static str {
        "root"
    }

    fn run(&self, config: &RuntimeConfig) -> Result<i32, RuntimeError> {
        if !is_effective_root() {
            return Err(RuntimeError::PermissionDenied(
                "root mode requires effective UID 0 (use su/sudo, `unshare -Ur`, or `--mode rootless`)"
                    .to_string(),
            ));
        }

        // On Android, an app process inherits Zygote's mount namespace where /data/user/0
        // and /data/data are marked MS_UNBINDABLE (causing unshare(CLONE_NEWNS) to drop them).
        // Switch to PID 1's clean mount namespace first, then immediately unshare a private
        // mount namespace so container mounts stay completely isolated.
        #[cfg(target_os = "android")]
        {
            if let Ok(init_mnt) = fs::File::open("/proc/1/ns/mnt") {
                use std::os::fd::AsRawFd;
                let rc = unsafe { libc::setns(init_mnt.as_raw_fd(), libc::CLONE_NEWNS) };
                if rc != 0 && config.verbose {
                    eprintln!(
                        "[root-backend] warning: setns(/proc/1/ns/mnt) failed: {}",
                        io::Error::last_os_error()
                    );
                }
            }
        }

        let rootfs = normalize_android_data_path(&fs::canonicalize(&config.rootfs)?);
        let normalized_binds: Vec<BindMount> = config
            .binds
            .iter()
            .map(|b| BindMount {
                host: normalize_android_data_path(&b.host),
                guest: b.guest.clone(),
                read_only: b.read_only,
            })
            .collect();

        // If Wayland is enabled and the host app exposes a Root Mode relay bridge
        // (`wayland-root-bridge`), pre-bind a per-session Wayland proxy before `fork()`
        // so guest SHM pools are mirrored into app-owned memfds (avoiding Android
        // SELinux cross-domain SCM_RIGHTS FD rejection from root -> untrusted_app).
        let mut effective_env = config.env.clone();
        let has_wayland = effective_env.iter().any(|(k, _)| k == "WAYLAND_DISPLAY");
        let bound_wayland_proxy = if has_wayland {
            let found = normalized_binds
                .iter()
                .find_map(|b| BoundWaylandProxy::bind_if_available(&b.host));
            if let Some(ref proxy) = found {
                for (k, v) in &mut effective_env {
                    if k == "WAYLAND_DISPLAY" {
                        *v = proxy.display_name().to_string();
                    }
                }
            }
            found
        } else {
            None
        };

        // Firefox (and other strict XDG apps) refuse to launch as root when XDG_RUNTIME_DIR
        // is owned by Android's non-root app UID (e.g. /run/lar owned by uid 10482).
        // Expose a root-owned 0700 /run/user/0 directory inside the chroot and symlink the
        // active Wayland/audio sockets from /run/lar into it.
        let wayland_display_name: Option<String> = effective_env
            .iter()
            .find(|(k, _)| k == "WAYLAND_DISPLAY")
            .map(|(_, v)| v.clone());
        let mut xdg_lar_src: Option<String> = None;
        for (k, v) in &mut effective_env {
            if k == "XDG_RUNTIME_DIR" && v == "/run/lar" {
                xdg_lar_src = Some(v.clone());
                *v = "/run/user/0".to_string();
            }
        }

        // Prepare CStrings before fork so the child does minimal work.
        let c_rootfs = cstring_from_path(&rootfs)?;
        let c_cwd = CString::new(config.cwd.as_bytes())
            .map_err(|_| RuntimeError::InvalidConfig("cwd contains NUL byte".to_string()))?;
        let c_cmd: Vec<CString> = config
            .command
            .iter()
            .map(|s| {
                CString::new(s.as_bytes())
                    .map_err(|_| RuntimeError::InvalidConfig("argument contains NUL".to_string()))
            })
            .collect::<Result<_, _>>()?;
        let c_env = build_default_env(&effective_env)?;

        // Save original mount namespace fd so we can gracefully fall back on Samsung KDP
        // kernels where unshare(CLONE_NEWNS) drops /data from the new namespace.
        let orig_mnt_ns = fs::File::open("/proc/self/ns/mnt").ok();

        // Create mount/UTS/IPC/PID namespaces before forking so the child becomes PID 1
        // in the new PID namespace when permitted by the kernel.
        let mut have_pidns = false;
        let mut isolated_mntns = false;
        let full_flags =
            libc::CLONE_NEWNS | libc::CLONE_NEWPID | libc::CLONE_NEWUTS | libc::CLONE_NEWIPC;
        if unsafe { libc::unshare(full_flags) } == 0 {
            have_pidns = true;
            isolated_mntns = true;
        } else if unsafe { libc::unshare(libc::CLONE_NEWNS) } == 0 {
            isolated_mntns = true;
        }

        // Verify rootfs is still visible after CLONE_NEWNS (Samsung KDP drops /data mounts).
        if isolated_mntns && !rootfs.is_dir() {
            if config.verbose {
                eprintln!(
                    "[root-backend] CLONE_NEWNS hid rootfs (Samsung KDP); restoring mount ns with tracked umount2 teardown"
                );
            }
            if let Some(ref orig) = orig_mnt_ns {
                use std::os::fd::AsRawFd;
                unsafe {
                    libc::setns(orig.as_raw_fd(), libc::CLONE_NEWNS);
                }
            }
            isolated_mntns = false;
            if !have_pidns {
                if unsafe {
                    libc::unshare(libc::CLONE_NEWPID | libc::CLONE_NEWUTS | libc::CLONE_NEWIPC)
                } == 0
                {
                    have_pidns = true;
                }
            }
        }
        drop(orig_mnt_ns);

        let pid = unsafe { libc::fork() };
        if pid < 0 {
            return Err(RuntimeError::Syscall {
                context: "fork",
                err: io::Error::last_os_error(),
            });
        }

        if pid == 0 {
            drop(bound_wayland_proxy);
            // Put guest root process into its own session/process group so terminating
            // core-runtime cleanly signals the entire guest process tree.
            unsafe {
                libc::setsid();
            }
            // Child process inside the new namespaces.
            if let Err(err) = setup_root_container(
                &rootfs,
                &c_rootfs,
                &c_cwd,
                &normalized_binds,
                have_pidns,
                isolated_mntns,
                xdg_lar_src.as_deref(),
                wayland_display_name.as_deref(),
                config.verbose,
            ) {
                eprintln!("[root-backend] container setup failed (rootfs={}): {err}", rootfs.display());
                unsafe { libc::_exit(126) };
            }

            let mut argv_ptrs: Vec<*const libc::c_char> =
                c_cmd.iter().map(|s| s.as_ptr()).collect();
            argv_ptrs.push(std::ptr::null());

            let mut envp_ptrs: Vec<*const libc::c_char> =
                c_env.iter().map(|s| s.as_ptr()).collect();
            envp_ptrs.push(std::ptr::null());

            // Resolve PATH manually inside the new rootfs if command has no '/'.
            if config.command[0].contains('/') {
                unsafe { libc::execve(c_cmd[0].as_ptr(), argv_ptrs.as_ptr(), envp_ptrs.as_ptr()) };
            } else {
                for dir in [
                    "/usr/local/sbin",
                    "/usr/local/bin",
                    "/usr/sbin",
                    "/usr/bin",
                    "/sbin",
                    "/bin",
                ] {
                    let candidate = format!("{dir}/{}", config.command[0]);
                    if let Ok(c_cand) = CString::new(candidate) {
                        unsafe {
                            libc::execve(c_cand.as_ptr(), argv_ptrs.as_ptr(), envp_ptrs.as_ptr())
                        };
                    }
                }
            }

            let err = io::Error::last_os_error();
            eprintln!("[root-backend] execve '{}' failed: {err}", config.command[0]);
            unsafe { libc::_exit(127) };
        }

        // Register child PGID for SIGTERM/SIGINT forwarding so stopping a session
        // terminates the entire guest process tree before unmounting.
        ACTIVE_CHILD_PID.store(pid, Ordering::Relaxed);
        unsafe {
            let handler = forward_termination_signal as *const () as libc::sighandler_t;
            libc::signal(libc::SIGTERM, handler);
            libc::signal(libc::SIGINT, handler);
            libc::signal(libc::SIGHUP, handler);
        }

        // Start the Wayland SHM proxy thread in the parent after fork().
        let _wayland_proxy_handle = bound_wayland_proxy.map(|p| p.spawn());

        // Parent: reap child and propagate exit status.
        let mut status: libc::c_int = 0;
        loop {
            let res = unsafe { libc::waitpid(pid, &mut status, 0) };
            if res < 0 {
                let err = io::Error::last_os_error();
                if err.raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                ACTIVE_CHILD_PID.store(0, Ordering::Relaxed);
                return Err(RuntimeError::Syscall {
                    context: "waitpid",
                    err,
                });
            }
            break;
        }
        ACTIVE_CHILD_PID.store(0, Ordering::Relaxed);
        // Ensure no stray child processes in the guest's process group survive exit.
        unsafe {
            libc::kill(-pid, libc::SIGKILL);
        }

        // Clean up container mounts when running without an isolated mount namespace.
        if !isolated_mntns {
            teardown_root_mounts(&rootfs, &normalized_binds);
        }

        Ok(decode_wait_status(status))
    }
}

fn teardown_root_mounts(rootfs: &Path, binds: &[BindMount]) {
    for bind in binds.iter().rev() {
        let rel = bind.guest.trim_start_matches('/');
        safe_private_umount(&rootfs.join(rel));
    }
    safe_private_umount(&rootfs.join("dev/shm"));
    safe_private_umount(&rootfs.join("dev/pts"));
    for node in [
        "null", "zero", "full", "random", "urandom", "tty", "kgsl-3d0", "ashmem", "ion",
    ] {
        safe_private_umount(&rootfs.join("dev").join(node));
    }
    for d in ["dma_heap", "dri"] {
        safe_private_umount(&rootfs.join("dev").join(d));
    }
    safe_private_umount(&rootfs.join("dev"));
    safe_private_umount(&rootfs.join("sys"));
    safe_private_umount(&rootfs.join("proc"));
}

fn is_mounted(target: &Path) -> bool {
    let Ok(mounts) = fs::read_to_string("/proc/mounts") else {
        return false;
    };
    let needle = target.to_string_lossy();
    mounts
        .lines()
        .any(|line| line.split_whitespace().nth(1) == Some(needle.as_ref()))
}

/// Mark the target mountpoint MS_PRIVATE before detaching so unmount events can
/// NEVER propagate back to host Android shared mount peer groups.
fn safe_private_umount(path: &Path) {
    if let Ok(c) = CString::new(path.as_os_str().as_bytes()) {
        unsafe {
            libc::mount(
                std::ptr::null(),
                c.as_ptr(),
                std::ptr::null(),
                libc::MS_REC | libc::MS_PRIVATE,
                std::ptr::null(),
            );
            libc::umount2(c.as_ptr(), libc::MNT_DETACH);
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn setup_root_container(
    rootfs: &Path,
    c_rootfs: &CString,
    c_cwd: &CString,
    binds: &[BindMount],
    have_pidns: bool,
    isolated_mntns: bool,
    xdg_lar_src: Option<&str>,
    wayland_display_name: Option<&str>,
    verbose: bool,
) -> io::Result<()> {
    // Isolate mount propagation only when we own a private mount namespace.
    let c_slash = CString::new("/").unwrap();
    if isolated_mntns {
        let res = unsafe {
            libc::mount(
                std::ptr::null(),
                c_slash.as_ptr(),
                std::ptr::null(),
                libc::MS_REC | libc::MS_SLAVE,
                std::ptr::null(),
            )
        };
        if res != 0 && verbose {
            eprintln!(
                "[root-backend] warning: mount --make-rslave / failed: {}",
                io::Error::last_os_error()
            );
        }
    }

    // Best-effort hostname inside UTS namespace.
    let host = b"linux-android-runner";
    unsafe {
        libc::sethostname(host.as_ptr() as *const libc::c_char, host.len() as _);
    }

    // Mount fresh /proc (never bind-mount host /proc recursively in a non-isolated ns).
    let proc_dst = rootfs.join("proc");
    if !proc_dst.is_dir() {
        fs::create_dir_all(&proc_dst).map_err(|e| {
            io::Error::new(e.kind(), format!("create_dir_all({}): {e}", proc_dst.display()))
        })?;
    }
    let c_proc_dst = CString::new(proc_dst.as_os_str().as_bytes()).unwrap();
    let c_proc = CString::new("proc").unwrap();
    let mut proc_mounted = false;
    if !isolated_mntns && is_mounted(&proc_dst) {
        proc_mounted = true;
    } else if have_pidns || !isolated_mntns {
        let r = unsafe {
            libc::mount(
                c_proc.as_ptr(),
                c_proc_dst.as_ptr(),
                c_proc.as_ptr(),
                0,
                std::ptr::null(),
            )
        };
        if r == 0 {
            make_private(&c_proc_dst);
            proc_mounted = true;
        }
    }
    if !proc_mounted && isolated_mntns {
        let c_host_proc = CString::new("/proc").unwrap();
        let r = unsafe {
            libc::mount(
                c_host_proc.as_ptr(),
                c_proc_dst.as_ptr(),
                std::ptr::null(),
                libc::MS_BIND | libc::MS_REC,
                std::ptr::null(),
            )
        };
        if r == 0 {
            make_private(&c_proc_dst);
        } else if verbose {
            eprintln!(
                "[root-backend] warning: mounting /proc failed: {}",
                io::Error::last_os_error()
            );
        }
    }

    // Mount fresh sysfs (non-shared, zero host mount propagation).
    let sys_dst = rootfs.join("sys");
    let _ = fs::create_dir_all(&sys_dst);
    let c_sys_dst = CString::new(sys_dst.as_os_str().as_bytes()).unwrap();
    let c_sysfs = CString::new("sysfs").unwrap();
    if isolated_mntns || !is_mounted(&sys_dst) {
        let r_sys = unsafe {
            libc::mount(
                c_sysfs.as_ptr(),
                c_sys_dst.as_ptr(),
                c_sysfs.as_ptr(),
                libc::MS_RDONLY | libc::MS_NOSUID | libc::MS_NODEV | libc::MS_NOEXEC,
                std::ptr::null(),
            )
        };
        if r_sys == 0 {
            make_private(&c_sys_dst);
        }
    }

    // Mount a private tmpfs on <rootfs>/dev so device bind mounts work cleanly even
    // when /data is mounted with `nodev` (Android) and leave no artifacts on disk.
    let dev_dst = rootfs.join("dev");
    if !dev_dst.is_dir() {
        fs::create_dir_all(&dev_dst).map_err(|e| {
            io::Error::new(e.kind(), format!("create_dir_all({}): {e}", dev_dst.display()))
        })?;
    }
    let c_tmpfs = CString::new("tmpfs").unwrap();
    let c_dev_dst = CString::new(dev_dst.as_os_str().as_bytes()).unwrap();
    let c_dev_opts = CString::new("mode=0755,size=64m").unwrap();
    if isolated_mntns || !is_mounted(&dev_dst) {
        let r_dev = unsafe {
            libc::mount(
                c_tmpfs.as_ptr(),
                c_dev_dst.as_ptr(),
                c_tmpfs.as_ptr(),
                0,
                c_dev_opts.as_ptr() as *const libc::c_void,
            )
        };
        if r_dev == 0 {
            make_private(&c_dev_dst);
        }
    }

    // Bind-mount individual standard /dev nodes + GPU nodes (non-recursive + MS_PRIVATE).
    for node in [
        "null", "zero", "full", "random", "urandom", "tty", "kgsl-3d0", "ashmem", "ion",
    ] {
        let host_node = Path::new("/dev").join(node);
        if !host_node.exists() {
            continue;
        }
        let target = dev_dst.join(node);
        if !target.exists() {
            let _ = OpenOptions::new().create(true).write(true).open(&target);
        }
        if !isolated_mntns && is_mounted(&target) {
            continue;
        }
        let _ = bind_mount_raw(&host_node, &target, false);
    }
    for dev_dir in ["dri", "dma_heap"] {
        let host_dir = Path::new("/dev").join(dev_dir);
        if host_dir.is_dir() {
            let target = dev_dst.join(dev_dir);
            let _ = fs::create_dir_all(&target);
            if isolated_mntns || !is_mounted(&target) {
                let _ = bind_mount_raw(&host_dir, &target, false);
            }
        }
    }

    // Mount a dedicated isolated `devpts` instance (newinstance,ptmxmode=0666) and
    // symlink /dev/ptmx -> pts/ptmx so PTYs work cleanly without touching host /dev/pts.
    let pts_dst = dev_dst.join("pts");
    let _ = fs::create_dir_all(&pts_dst);
    let c_pts_dst = CString::new(pts_dst.as_os_str().as_bytes()).unwrap();
    let c_devpts = CString::new("devpts").unwrap();
    let c_pts_opts = CString::new("newinstance,ptmxmode=0666,mode=0620").unwrap();
    if isolated_mntns || !is_mounted(&pts_dst) {
        let r_pts = unsafe {
            libc::mount(
                c_devpts.as_ptr(),
                c_pts_dst.as_ptr(),
                c_devpts.as_ptr(),
                0,
                c_pts_opts.as_ptr() as *const libc::c_void,
            )
        };
        if r_pts == 0 {
            make_private(&c_pts_dst);
            let ptmx_link = dev_dst.join("ptmx");
            let _ = fs::remove_file(&ptmx_link);
            let _ = std::os::unix::fs::symlink("pts/ptmx", &ptmx_link);
        } else if Path::new("/dev/ptmx").exists() {
            let target = dev_dst.join("ptmx");
            if !target.exists() {
                let _ = OpenOptions::new().create(true).write(true).open(&target);
            }
            let _ = bind_mount_raw(Path::new("/dev/ptmx"), &target, false);
        }
    }

    // Standard /dev/fd and stdio symlinks + /dev/shm tmpfs.
    for (link, target) in [
        ("fd", "/proc/self/fd"),
        ("stdin", "/proc/self/fd/0"),
        ("stdout", "/proc/self/fd/1"),
        ("stderr", "/proc/self/fd/2"),
    ] {
        let link_path = dev_dst.join(link);
        if !link_path.exists() {
            let _ = std::os::unix::fs::symlink(target, &link_path);
        }
    }
    let shm_dst = dev_dst.join("shm");
    let _ = fs::create_dir_all(&shm_dst);
    let c_shm_dst = CString::new(shm_dst.as_os_str().as_bytes()).unwrap();
    let c_shm_opts = CString::new("mode=1777").unwrap();
    if isolated_mntns || !is_mounted(&shm_dst) {
        let _ = unsafe {
            libc::mount(
                c_tmpfs.as_ptr(),
                c_shm_dst.as_ptr(),
                c_tmpfs.as_ptr(),
                0,
                c_shm_opts.as_ptr() as *const libc::c_void,
            )
        };
    }

    // Ensure /tmp is world-writable with sticky bit (required by apt, Wayland, compilers).
    let tmp_dst = rootfs.join("tmp");
    let _ = fs::create_dir_all(&tmp_dst);
    let c_tmp_dst = CString::new(tmp_dst.as_os_str().as_bytes()).unwrap();
    unsafe {
        libc::chmod(c_tmp_dst.as_ptr(), 0o1777);
    }

    // On Android kernels with CONFIG_ANDROID_PARANOID_NETWORK, include AID_INET (3003)
    // in supplementary groups so network sockets work for both root and sub-users.
    #[cfg(target_os = "android")]
    unsafe {
        let gids: [libc::gid_t; 3] = [0, 3003, 3004];
        libc::setgroups(gids.len() as _, gids.as_ptr());
    }

    // Apply user-requested bind mounts.
    for bind in binds {
        let rel = bind.guest.trim_start_matches('/');
        let target = rootfs.join(rel);
        if bind.host.is_dir() {
            fs::create_dir_all(&target)?;
        } else {
            if let Some(parent) = target.parent() {
                fs::create_dir_all(parent)?;
            }
            if !target.exists() {
                let _ = OpenOptions::new().create(true).write(true).open(&target)?;
            }
        }
        if !isolated_mntns && is_mounted(&target) {
            safe_private_umount(&target);
        }
        bind_mount_raw(&bind.host, &target, bind.read_only)?;
    }

    // Enter chroot jail.
    if unsafe { libc::chroot(c_rootfs.as_ptr()) } != 0 {
        return Err(io::Error::last_os_error());
    }

    // Create a root-owned 0700 /run/user/0 runtime dir and symlink Wayland/audio sockets
    // from /run/lar so strict XDG apps like Firefox start cleanly under UID 0.
    if let Some(src_dir) = xdg_lar_src {
        let rt_dir = Path::new("/run/user/0");
        let _ = fs::create_dir_all(rt_dir);
        if let Ok(c_rt) = CString::new("/run/user/0") {
            unsafe {
                libc::chown(c_rt.as_ptr(), 0, 0);
                libc::chmod(c_rt.as_ptr(), 0o700);
            }
        }
        if let Ok(entries) = fs::read_dir(rt_dir) {
            for entry in entries.flatten() {
                let name = entry.file_name();
                if let Some(s) = name.to_str() {
                    if s.starts_with("wayland-root-") && !entry.path().exists() {
                        let _ = fs::remove_file(entry.path());
                    }
                }
            }
        }
        if let Some(wl_name) = wayland_display_name {
            let link_path = rt_dir.join(wl_name);
            let _ = fs::remove_file(&link_path);
            let _ = std::os::unix::fs::symlink(format!("{src_dir}/{wl_name}"), &link_path);
        }
        for sock_name in ["wayland-0", "pulse-native", "audio-pcm", "audio-pipe", "vpu-codec"] {
            let link_path = rt_dir.join(sock_name);
            let _ = fs::remove_file(&link_path);
            let _ = std::os::unix::fs::symlink(format!("{src_dir}/{sock_name}"), &link_path);
        }
    }

    if unsafe { libc::chdir(c_cwd.as_ptr()) } != 0 {
        // Fallback to `/` if requested cwd doesn't exist inside rootfs.
        if unsafe { libc::chdir(c_slash.as_ptr()) } != 0 {
            return Err(io::Error::last_os_error());
        }
    }

    Ok(())
}

fn make_private(c_target: &CString) {
    unsafe {
        libc::mount(
            std::ptr::null(),
            c_target.as_ptr(),
            std::ptr::null(),
            libc::MS_PRIVATE,
            std::ptr::null(),
        );
    }
}

fn bind_mount_raw(src: &Path, dst: &Path, read_only: bool) -> io::Result<()> {
    let c_src = CString::new(src.as_os_str().as_bytes())
        .map_err(|_| io::Error::from_raw_os_error(libc::EINVAL))?;
    let c_dst = CString::new(dst.as_os_str().as_bytes())
        .map_err(|_| io::Error::from_raw_os_error(libc::EINVAL))?;

    // Use non-recursive MS_BIND and immediately mark MS_PRIVATE so mount/umount
    // events on this bind mount can never propagate to host Android shared mounts.
    let r = unsafe {
        libc::mount(
            c_src.as_ptr(),
            c_dst.as_ptr(),
            std::ptr::null(),
            libc::MS_BIND,
            std::ptr::null(),
        )
    };
    if r != 0 {
        return Err(io::Error::last_os_error());
    }
    make_private(&c_dst);

    if read_only {
        let r_ro = unsafe {
            libc::mount(
                std::ptr::null(),
                c_dst.as_ptr(),
                std::ptr::null(),
                libc::MS_BIND | libc::MS_REMOUNT | libc::MS_RDONLY,
                std::ptr::null(),
            )
        };
        if r_ro != 0 {
            // Mirror OneOS's safety guardrail: if making a read-only bind mount fails,
            // immediately detach it so Android host storage is never accidentally exposed RW.
            let err = io::Error::last_os_error();
            safe_private_umount(dst);
            return Err(err);
        }
    }

    Ok(())
}

fn normalize_android_data_path(path: &Path) -> std::path::PathBuf {
    if let Ok(suffix) = path.strip_prefix("/data/user/0") {
        let direct = Path::new("/data/data").join(suffix);
        if direct.exists() {
            return direct;
        }
    }
    path.to_path_buf()
}

fn cstring_from_path(p: &Path) -> Result<CString, RuntimeError> {
    CString::new(p.as_os_str().as_bytes())
        .map_err(|_| RuntimeError::InvalidConfig("path contains NUL byte".to_string()))
}

pub fn build_default_env(extra: &[(String, String)]) -> Result<Vec<CString>, RuntimeError> {
    let mut pairs: Vec<(String, String)> = vec![
        (
            "PATH".to_string(),
            "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin".to_string(),
        ),
        ("HOME".to_string(), "/root".to_string()),
        ("TERM".to_string(), "xterm-256color".to_string()),
        ("LANG".to_string(), "C.UTF-8".to_string()),
    ];

    for (k, v) in extra {
        if let Some(existing) = pairs.iter_mut().find(|(ek, _)| ek == k) {
            existing.1 = v.clone();
        } else {
            pairs.push((k.clone(), v.clone()));
        }
    }

    pairs
        .into_iter()
        .map(|(k, v)| {
            CString::new(format!("{k}={v}"))
                .map_err(|_| RuntimeError::InvalidConfig("env entry contains NUL".to_string()))
        })
        .collect()
}
