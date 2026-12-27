# linux-android-runner

Native runtime for executing ARM64 Linux CLI and graphical applications on Android with parallel support for **Rootless Mode** (`seccomp_unotify` + `SECCOMP_IOCTL_NOTIF_ADDFD` + userspace VFS + zero-dependency `execve` interposer, without `ptrace`/PRoot) and **Root Mode** (Linux namespaces + bind mounts + `chroot`).

See [docs/SPEC.md](docs/SPEC.md) for the full architecture and hardware engineering notes.

## Completed Phases (End-to-End MVP Verified on Samsung Galaxy S25 / Android 17)

- **Phase 1 — Dual-Mode CLI Runtime:** `core-runtime/` (Rust) + `exec-shim/` (`liblar_exec_shim.so`, `-nostdlib`, zero `DT_NEEDED`), verified on both Alpine (`musl`) and Debian `testing` (`glibc`).
- **Phase 2 — Native Wayland Windows:** `wayland-bridge/` pure-Rust compositor (`wl_compositor`, `wl_subcompositor`, `wl_shm`, `xdg_wm_base`, `wl_output`, `wl_seat` + XKB keymap, `wl_data_device_manager`) mapping each `xdg_toplevel` to an independent Android `WaylandWindowActivity` (`documentLaunchMode="intoExisting"`) with touch and keyboard input.
- **Phase 3 — GPU & Audio:** `zwp_linux_dmabuf_v1` + Adreno EGL/GLES3 presenter (`EGL_EXT_image_dma_buf_import` zero-copy DMA-BUF + GPU-swizzled `wl_shm`), GPU device passthrough (`/dev/kgsl-3d0`, `/dev/dma_heap/*`, `/dev/dri/*`), and low-latency Android **AAudio** (`libaaudio.so`) bridge.
- **Phase 4 — Zero-Config Packaging:** Built-in one-tap rootfs bootstrapper (Alpine+`foot` and Debian `testing` ARM64) with Android SELinux-safe hardlink-to-symlink TAR extractor, per-mode rootfs isolation (`rootfs-rootless` / `rootfs-root`), anti-Phantom Process Killer `LinuxSessionService` (`ForegroundService`), and `.desktop` native app launcher.

## Quick Start

```bash
# Build native ARM64 libraries (core-runtime, liblar_exec_shim.so, wayland-bridge) & debug APK
./scripts/build-android.sh

# Install APK on a clean Android 11+ device (targetSdk=28 for untrusted_app_27 W^X)
adb install --bypass-low-target-sdk-block android-app/app/build/outputs/apk/debug/app-debug.apk

# Run host CLI verification suites
./scripts/test-phase1-alpine.sh
./scripts/test-phase1-debian.sh local
```
