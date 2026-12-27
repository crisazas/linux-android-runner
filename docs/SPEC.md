# linux-android-runner — Master Architecture Specification

A native runtime for executing ARM64 Linux CLI and graphical applications on Android, designed from day one with **parallel Root Mode and Rootless Mode** over a shared modular architecture.

---

## 1. Design Principles

1. **Strictly incremental, phased development:** Every phase has a concrete Definition of Done verified before moving to the next phase.
2. **Dual-mode architecture (Root + Rootless in parallel):**
   - Everything above `core-runtime` (rootfs management, Wayland compositor, Android windowing, GPU & audio bridges) is completely agnostic to the isolation backend.
   - `core-runtime` exposes a unified `ContainerBackend` trait with two interchangeable implementations:
     - **`RootBackend` (Root Mode):** Uses native Linux kernel primitives (`unshare` with `CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWIPC`, private mount propagation `MS_REC | MS_PRIVATE`, bind mounts, and `chroot`/`pivot_root`). Delivers native speed and 100% `glibc`/ELF compatibility, while also serving as the *golden reference oracle* for differential testing of rootless mode.
     - **`RootlessBackend` (Rootless Mode):** Uses `seccomp_unotify` (`SECCOMP_FILTER_FLAG_NEW_LISTENER`) + `SECCOMP_IOCTL_NOTIF_ADDFD` + userspace VFS path translation + `PT_INTERP`-aware ELF bootstrapping, without `ptrace`/PRoot.
     - **`auto`:** Selects `RootBackend` when `geteuid() == 0` (or when launched via a privileged `su` helper daemon on Android), and `RootlessBackend` otherwise.
3. **Hybrid distribution strategy:**
   - **Alpine Linux (`musl`, ~3–4 MB):** Fast smoke-test & CI target for Phase 1 local/ADB validation.
   - **Debian `testing` ARM64 (`glibc`):** Primary target distribution validated before closing Phase 1 and used for Phases 2–4 (broad desktop app compatibility and up-to-date Mesa builds for Turnip/Zink in Phase 3).

---

## 2. Technology Stack

- **Core runtime (`core-runtime`):** Rust (`aarch64-linux-android` API 30+ and `x86_64-unknown-linux-gnu` for host tests).
- **Embedded Wayland compositor (`wayland-bridge`, Phase 2+):** Rust (`wayland-server` / `smithay`) exposed to Android via JNI.
- **Android UI & services (`android-app`, Phase 2/4):** Kotlin + Jetpack Compose, minSdk 30 (Android 11+).

---

## 3. Repository Layout

```text
linux-android-runner/
├── docs/
│   └── SPEC.md                  # Master architecture specification
├── core-runtime/                # Rust crate: CLI + library with RootBackend and RootlessBackend
│   ├── Cargo.toml
│   └── src/
│       ├── main.rs              # Standalone CLI (--mode, --rootfs, --bind, -- <cmd>)
│       ├── lib.rs               # Public runtime config & API
│       ├── backend/
│       │   ├── mod.rs           # ContainerBackend trait & mode selection
│       │   ├── root.rs          # Root backend: namespaces + bind mounts + chroot
│       │   └── rootless.rs      # Rootless backend: seccomp_unotify supervisor + ELF loader
│       ├── elf.rs               # ELF64 PT_INTERP & shebang inspector (musl + glibc loader invocation)
│       ├── mem.rs               # Safe remote memory read/write (process_vm_readv/writev + /proc/pid/mem fallback)
│       ├── seccomp.rs           # Multi-arch BPF filter (x86_64 + aarch64) & unotify ioctl wrappers
│       ├── vfs.rs               # Path normalization, in-rootfs symlink resolution, bind mounts
│       └── syscalls/            # Handlers: openat, statx/fstatat, faccessat, readlinkat, chdir/getcwd, execve
├── wayland-bridge/              # Phase 2: Wayland server + SurfaceView/JNI bridge
├── android-app/                 # Phase 2/4: Kotlin app (Activities per window, ForegroundService, root/rootless UX)
└── scripts/
    └── test-phase1-alpine.sh    # Automated Alpine minirootfs download & verification script
```

---

## 4. Phased Roadmap (Incremental MVP)

| Phase | Concrete Objective | Definition of Done |
| :--- | :--- | :--- |
| **Phase 1: Dual-Mode CLI Runtime (Root + Rootless without `ptrace`)** | Run Linux ARM64/x86_64 binaries in Root Mode (namespaces + `chroot`) and Rootless Mode (`seccomp_unotify` + `ADDFD` + VFS) from CLI/ADB. Validate Alpine (`musl`) first, then add Debian `testing` (`glibc`) before closing Phase 1. | Run `/bin/busybox ls /` and `/bin/sh -c "ls /etc && cat /etc/os-release"` inside the virtualized rootfs in both modes without `PRoot`. |
| **Phase 2: Native Wayland Windows (CPU)** | Start the embedded Wayland server in the Android app (shared by both modes via a socket in `$XDG_RUNTIME_DIR`) and map each `xdg_toplevel` to an independent `Activity` (`documentLaunchMode="intoExisting"`). | Open `weston-terminal` or `foot` (in both root and rootless modes) and see it as its own window in Android Recents with working touch and keyboard input. |
| **Phase 3: GPU & Audio** | Replace CPU buffer copies (`wl_shm`) with shared GPU buffers (`AHardwareBuffer` / Vulkan / Mesa Turnip+Zink) and add an AAudio bridge. Root mode accesses GPU device nodes directly; rootless mode bridges via socket/ICD. | Run `glxgears` or a GPU-accelerated GTK4/Qt6 app smoothly with working audio. |
| **Phase 4: Zero-Config Packaging** | Integrate automatic rootfs download (Debian `testing` ARM64), automatic Root (`su` Magisk/KernelSU) vs Rootless detection with rootfs permission isolation, anti-Phantom Process Killer Foreground Service, and native app launcher with icons. | Install the APK on a clean device (rooted or unrooted) and launch a graphical Linux app in fewer than 3 taps. |

---

## 5. Critical Phase 1 Engineering Notes

### 5.1. `execve` and `PT_INTERP` under `seccomp_unotify` (`RootlessBackend`)
- `SECCOMP_IOCTL_NOTIF_ADDFD` cleanly handles `openat` by opening the translated host file in the supervisor and injecting the resulting file descriptor into the tracee.
- During `execve`, the Linux kernel opens the ELF dynamic linker (`PT_INTERP`, e.g., `/lib/ld-musl-aarch64.so.1` or `/lib/ld-linux-aarch64.so.1`) directly in host VFS without triggering `seccomp_unotify`, and `SECCOMP_IOCTL_NOTIF_SEND` cannot rewrite syscall registers (`filename`/`argv`).
- **Implemented solution (no `ptrace`):**
  1. Initial launch (`elf.rs`) inspects the target ELF/shebang and invokes the guest dynamic linker directly (`<rootfs>/lib/ld-*.so.* --argv0 ... --library-path ...`).
  2. Nested `execve`/`execveat`/`execv`/`execvp`/`execvpe` calls inside subshells are intercepted by `exec-shim/lar_exec_shim.c` (`liblar_exec_shim.so`), a tiny libc-free (`-nostdlib`, zero `DT_NEEDED`) PIC library loaded via read-only bind mount (`/.lar/liblar_exec_shim.so`) that works identically on both `musl` (Alpine) and `glibc` (Debian).
  3. On Android 10+ (W^X), `liblar_exec_shim.so` must live alongside executable native libraries (`jniLibs/arm64-v8a/` in APK mode, or `/data/local/tmp/` in ADB mode).

### 5.2. Android Hardware Findings (Validated on Galaxy S25 / Android 17 / Kernel 6.6.127)
- **Zero Bionic wrappers after `SECCOMP_SET_MODE_FILTER`:** In the forked child, calling Android Bionic's `libc::sendmsg` or `fdsan`-wrapped `close` after installing the `seccomp_unotify` filter can trigger an internal `openat` before the supervisor receives the listener FD, causing a deadlock. The child must pre-build the BPF filter before `fork()` and use raw `libc::syscall(SYS_sendmsg / SYS_close / SYS_read / SYS_execve)` until `execve`.
- **Android SELinux hardlink restriction (Rootless):** SELinux blocks `link(2)` hardlinks in `/data/local/tmp` and `untrusted_app` data directories. `TarGzExtractor.kt` converts tar `LNKTYPE` hardlinks into relative symlinks automatically during extraction.
- **KernelSU / Samsung KDP Root Mode mount isolation:** Apps run inside Zygote's read-only `/data/user/0` overlay, and Samsung KDP kernels can drop `/data` mounts inside `unshare(CLONE_NEWNS)`. `RootBackend` switches into PID 1's mount namespace (`setns(/proc/1/ns/mnt)`), tries `unshare(CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWIPC)`, verifies `rootfs.is_dir()`, and on Samsung KDP automatically restores the mount namespace while tracking and detaching (`umount2(MNT_DETACH)`) every container mount cleanly on exit.
- **`apt` under Android kernels (`CONFIG_ANDROID_PARANOID_NETWORK`):** Debian's `_apt` user lacks `AID_INET` (GID 3003), so `RootfsManager` configures `/etc/apt/apt.conf.d/99android` (`APT::Sandbox::User "root";`) and `RootBackend` adds GID 3003 via `setgroups`.

### 5.3. Rootfs Permission Isolation Between Root and Rootless Modes
- Files created by UID 0 in Root Mode inside a shared rootfs directory can break write permissions if the same directory is later opened in Rootless Mode (`u0_aXXX`).
- Phases 2–4 will isolate rootfs storage profiles per mode or apply consistent UID ownership management.

### 5.4. Android App Sandbox Validation (`untrusted_app` vs `adb shell`)
- Validated `seccomp_unotify`, `SECCOMP_IOCTL_NOTIF_ADDFD`, and `process_vm_readv`/`writev` under both `adb shell` (`u:r:shell:s0`) and inside the Android app sandbox on Android 17 (Galaxy S25, SELinux Enforcing).
- **W^X (`app_data_file:file execute`) finding:** With `targetSdk >= 29`, Android's `untrusted_app` SELinux domain denies `execve()`/`mmap(PROT_EXEC)` on guest binaries extracted into `files/rootfs`. Using `targetSdk = 28` (`untrusted_app_27`, the same mechanism used by Termux) permits native guest ELF execution without root (while Phase 3/4 can also evaluate a pure anonymous-mapping ELF loader if Play Store `targetSdk` compliance is ever required).
