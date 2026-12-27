# wayland-bridge

Embedded pure-Rust Wayland compositor (`wayland-server` 0.31 + `wayland-protocols` 0.32) and low-latency **AAudio** bridge exposed to Android via JNI, EGL/GLES3, and `ANativeWindow`.

## Implemented Features (Phases 2 & 3)

- **Wayland Protocols:**
  - `wl_compositor` / `wl_subcompositor` / `wl_surface` / `wl_region` / `wl_callback`
  - `wl_shm` / `wl_shm_pool` / `wl_buffer` (`ARGB8888`, `XRGB8888`, `ABGR8888`, `XBGR8888`)
  - `zwp_linux_dmabuf_v1` (v3) / `zwp_linux_buffer_params_v1` (zero-copy DMA-BUF buffers)
  - `xdg_wm_base` / `xdg_surface` / `xdg_toplevel` / `xdg_positioner` / `xdg_popup`
  - `wl_output`
  - `wl_seat` / `wl_keyboard` (embedded US QWERTY XKB keymap via `memfd_create`) / `wl_touch` / `wl_pointer`
  - `wl_data_device_manager` / `wl_data_device` / `wl_data_source` / `wl_data_offer`
- **GPU Presentation (`egl_presenter.rs`):**
  - Zero-copy `zwp_linux_dmabuf_v1` import via `EGL_EXT_image_dma_buf_import` (`eglCreateImageKHR` -> `GL_TEXTURE_EXTERNAL_OES`) on Adreno EGL/GLES3.
  - GPU-swizzled `wl_shm` presentation (`GL_TEXTURE_2D` shader `.bgra` swizzle) with automatic `ANativeWindow_lock` CPU fallback.
- **Audio Bridge (`audio_bridge.rs`):**
  - Unix socket (`$XDG_RUNTIME_DIR/audio-pcm`, `LAR_AUDIO_SOCKET`) streaming `LARA` framed or raw PCM16/F32 directly into Android `libaaudio.so` (`LOW_LATENCY` output).

## Build & Test

```bash
cargo test
```
