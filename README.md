# linux-android-runner

Run native **ARM64 Linux CLI and GPU-accelerated desktop applications** directly on Android — with **zero root required** (no `ptrace`, no PRoot, no VNC/X11) and parallel support for **Root Mode**.

Each Linux GUI window is mapped natively to its own Android task in Recents via an embedded pure-Rust Wayland compositor, rendered zero-copy on the device GPU at up to **144 Hz**, with hardware video decoding (Android MediaCodec via VA-API) and low-latency audio (AAudio / PulseAudio).

See [docs/SPEC.md](docs/SPEC.md) for lower-level system design notes.

---

## Highlights

- **Rootless Mode (`seccomp_unotify` + zero-trap VFS fast-path):** Runs full **Debian Testing ARM64** (`glibc`) on stock unrooted Android 11+ using `SECCOMP_IOCTL_NOTIF_ADDFD` plus a zero-dependency `LD_PRELOAD` interposer (`liblar_exec_shim.so`, `-nostdlib`) that translates `*at()` paths directly in userspace via a BPF `LAR_BYPASS_DIRFD` fast-path — avoiding `ptrace`/PRoot overhead.
- **Root Mode:** Parallel namespace + bind-mount + `chroot` execution path on rooted devices, sharing the same Wayland, GPU, VPU, and audio bridges.
- **Universal Zero-Copy GPU Acceleration:**
  - **Qualcomm Adreno (KGSL):** Mesa **Turnip Vulkan 1.4 + Zink** directly over `/dev/kgsl-3d0` with `liblar_zink_wsi.so`.
  - **ARM Mali / Exynos / MediaTek / Tensor / PowerVR (Universal):**
    - **Direct Native GLES 3.2 / EGL 1.5 Pass-Through (`gles-bridge/`):** Custom guest `libEGL.so.1` + `libGLESv2.so.2` + `libwayland-egl.so.1` talking directly to Android's native vendor EGL/GLES driver over a lock-free **8 MiB `memfd` ring buffer** + **AFBC-compressed zero-copy `AHardwareBuffer`** swapchains (with automatic linear AHB fallback and a strict verified GL extension allowlist).
    - **Vulkan 1.3 via Mesa Venus (`libvirgl_server.so`):** Native Vulkan acceleration (e.g. `mpv --vo=gpu-next --gpu-api=vulkan`) presenting zero-copy `AHardwareBuffer` frames directly to the Wayland compositor.
- **Native Multi-Window Wayland Compositor (`wayland-bridge/`):** Pure-Rust Wayland server (`wl_compositor`, `wl_subcompositor`, `wl_shm`, `zwp_linux_dmabuf_v1`, `xdg_wm_base` toplevels + popups, `wl_output`, `wl_seat` + XKB, `wl_data_device_manager`) driven by Android `Choreographer` VSync across **60 / 90 / 120 / 144 Hz** displays.
- **Hardware Video & Audio:**
  - **VPU Decode (`vpu-vaapi/`):** Custom `lar_drv_video.so` VA-API driver bridging H.264 / HEVC / VP9 / AV1 decode to Android `AMediaCodec` over shared `memfd` buffers.
  - **Audio:** Low-latency **AAudio** (`libaaudio.so`) output bridge with PulseAudio (`module-pipe-sink`) & ALSA support.
- **Zero-Config Material 3 Expressive Android App (`android-app/`):**
  - One-tap Debian Testing ARM64 rootfs bootstrapper, expanded curated App Store (`Firefox ESR`, `Chromium`, `LibreOffice`, `GIMP`, `Inkscape`, `Krita`, `Blender`, `mpv`, `VLC`, `Audacity`, `Thunar`, `Geany`, `Foot`, etc.), plus **live Debian APT repository search** across 60,000+ packages with 1-tap install/remove and package details.
  - Adaptive phone & tablet UI with **Direct Touch** and **Trackpad** input modes, collapsible edge handle / top pull-down toolbar, floating keyboard toggle, dynamic **Render Scale (`100%` / `75%` / `60%`)**, **Android Shared Storage (`/mnt/android`)**, active process manager (**Running** tab), a diagnostic **GPU Backend Selector** (`Auto` / `Turnip` / `Native GLES` / `CPU`), and optional **Android Launcher integration** (expose installed Linux apps in Android's App Drawer & quick shortcuts, plus one-tap Home Screen pinning for any `apt` app with its real `.desktop` icon).
  - `LinuxSessionService` foreground service to protect active Linux sessions from Android's Phantom Process Killer.

---

## Universal GPU Architecture

| Device Family | OpenGL / GLES / WebGL / WebRender | Vulkan | Presentation Path |
| --- | --- | --- | --- |
| **Qualcomm Adreno** (`/dev/kgsl-3d0` + Turnip) | Mesa **Zink** over Turnip Vulkan 1.4 | Mesa **Turnip** (native KGSL) | Zero-copy DMA-BUF / `liblar_zink_wsi.so` |
| **ARM Mali / Exynos / MediaTek / Tensor / PowerVR** (unrooted universal) | **Direct Native GLES 3.2 / EGL 1.5 Bridge** (`gles-bridge/` over 8 MiB `memfd` ring) | Mesa **Venus** (`libvirgl_server.so` → Android `libvulkan.so`) | **True GPU-to-GPU Zero-Copy `AHardwareBuffer`** (AFBC with linear fallback, 32-byte `LARZ`/`AHB1` Wayland tokens) |
| **Fallback / Diagnostic** | CPU software renderer (selectable via System → `CPU`) | — | `wl_shm` |

---

## Verified Hardware & Live Benchmarks

| Device | Mode & GPU Backend | Verified Results |
| --- | --- | --- |
| **Samsung Galaxy S25** (Snapdragon / Adreno, Android 17) | Root & Rootless · **Turnip Vulkan 1.4 + Zink** | 120 Hz Choreographer VSync, Firefox ESR Hardware WebRender + WebGL, `mpv` VA-API hardware decode, GIMP, Foot |
| **Samsung Galaxy Tab S10 Lite (`SM-X400`)** (Exynos 1380 / ARM Mali-G68, stock unrooted Android 17, `1320×2089 @ 90 Hz`) | Rootless · **Native GLES 3.2 + Vulkan Venus Zero-Copy AHB** | `es2gears_wayland`: **89.6 FPS** (90 Hz panel locked)<br>Firefox WebGL Aquarium (`500` fish, `1024×1024`, Native 100%): **50–54 FPS** (56 FPS @ 1 fish)<br>`mpv` Vulkan 720p60: **60 FPS locked** (`0` steady-state drops)<br>`glxtest -w`: `VENDOR=ARM`, `RENDERER=Mali-G68` |

---

## Repository Structure

```text
linux-android-runner/
├── android-app/        # Kotlin Android app (Material 3 Expressive UI, WaylandWindowActivity, LinuxSessionService)
├── core-runtime/       # Rust dual-mode runtime (seccomp_unotify supervisor, BPF fast-path, VFS, root chroot)
├── exec-shim/          # Zero-dependency C interposers (liblar_exec_shim.so, liblar_zink_wsi.so)
├── gles-bridge/        # Direct native GLES 3.2 / EGL 1.5 pass-through bridge (guest libs + Android Bionic host server)
├── wayland-bridge/     # Pure-Rust Wayland compositor, EGL/AHB zero-copy presenter, AAudio & VPU servers, JNI bridge
├── vpu-vaapi/          # Linux VA-API driver (lar_drv_video.so) backed by Android AMediaCodec
├── scripts/            # Build scripts (build-android.sh, build-virgl.sh, build-shim.sh) & verify-device.sh harness
└── docs/SPEC.md        # Architecture specification and engineering notes
```

---

## Build & Install

### Prerequisites
- Linux host with **Rust** (`aarch64-linux-android` target installed via `rustup`)
- **Android NDK** (r29 / clang `aarch64-linux-android30-clang`) & **JDK 21**
- **Gradle** (`9.8.0` / `9.7.1` or on `PATH`), `aarch64-linux-gnu-gcc`, `python3`, `adb`

### Build & Deploy
```bash
# 1. Build all native ARM64 libraries (exec-shim, virgl/venus server, gles-bridge,
#    core-runtime, wayland-bridge) and assemble the debug APK
./scripts/build-android.sh

# 2. Install on any Android 11+ ARM64 device
#    (targetSdk=28 places the app in untrusted_app_27 so Rootless Mode can exec
#    binaries inside the app's private rootfs without root, same mechanism as Termux)
adb install -r --bypass-low-target-sdk-block android-app/app/build/outputs/apk/debug/app-debug.apk
```

---

## Universal Device Verification (Anti-Regression Suite)

Run the automated end-to-end verification suite against any connected Android device after making changes:

```bash
./scripts/verify-device.sh [adb-serial]
```

This single command verifies:
1. **Rust unit tests (`core-runtime` + `wayland-bridge`)** — cross-compiled to `aarch64-linux-android` and executed directly on the target device (or on host when `libc6-dev` is available).
2. **Wayland + GPU daemon sockets** (`wayland-0`, `lar-gles.sock`, `virgl-vtest`, `lar-ahb.sock`).
3. **Firefox `glxtest -w`** — confirms real hardware EGL/GLES vendor & renderer identity.
4. **`es2gears_wayland`** — validates sustained hardware zero-copy AHB FPS (`>= 45 FPS`).
5. **`mpv` Vulkan 720p60** — validates Venus/Turnip Vulkan zero-copy playback (`<= 6` steady-state drops).
6. **Firefox ESR Hardware WebRender** — validates WebRender startup + zero-copy AHB presentation with zero EGL errors or crashes.
7. **Clean daemon teardown** — verifies `0` lingering background GPU or Linux processes after stopping the app.
