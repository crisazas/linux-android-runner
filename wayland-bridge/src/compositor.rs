use std::collections::HashMap;
use std::io;
use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::Instant;

static HAS_PENDING_FRAME_CALLBACKS: AtomicBool = AtomicBool::new(false);

pub fn has_pending_frame_callbacks() -> bool {
    HAS_PENDING_FRAME_CALLBACKS.load(Ordering::Acquire)
}

use wayland_protocols::wp::linux_dmabuf::zv1::server::{
    zwp_linux_buffer_params_v1, zwp_linux_dmabuf_v1,
};
use wayland_protocols::wp::viewporter::server::{wp_viewport, wp_viewporter};
use wayland_protocols::xdg::shell::server::{
    xdg_popup, xdg_positioner, xdg_surface, xdg_toplevel, xdg_wm_base,
};
use wayland_server::backend::{ClientData, ClientId, DisconnectReason, ObjectId};
use wayland_server::protocol::{
    wl_buffer, wl_callback, wl_compositor, wl_data_device, wl_data_device_manager, wl_data_offer,
    wl_data_source, wl_keyboard, wl_output, wl_pointer, wl_region, wl_seat, wl_shm, wl_shm_pool,
    wl_subcompositor, wl_subsurface, wl_surface, wl_touch,
};
use wayland_server::{
    Client, DataInit, Dispatch, Display, DisplayHandle, GlobalDispatch, ListeningSocket, New,
    Resource, WEnum,
};

use crate::ahb::{self, AhbBuffer};
use crate::android_window::{NativeWindow, ShmPixelFormat};
use crate::egl_presenter::{
    compute_fit_rect, DamageRect, DmabufPresentInfo, OverlaySource, PopupOverlay,
    DRM_FORMAT_ABGR8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_MOD_LINEAR, DRM_FORMAT_XBGR8888,
    DRM_FORMAT_XRGB8888,
};
use crate::root_relay::RootRelayHandle;
use crate::xkb_keymap;

pub const TOUCH_DOWN: i32 = 0;
pub const TOUCH_UP: i32 = 1;
pub const TOUCH_MOVE: i32 = 2;
pub const TOUCH_CANCEL: i32 = 3;

pub const POINTER_MOVE: i32 = 0;
pub const POINTER_BUTTON_DOWN: i32 = 1;
pub const POINTER_BUTTON_UP: i32 = 2;
pub const POINTER_SCROLL: i32 = 3;

pub trait WindowEventCallback: Send + Sync + 'static {
    fn on_toplevel_created(&self, window_id: u64, title: &str, app_id: &str);
    fn on_toplevel_title_changed(&self, window_id: u64, title: &str);
    fn on_toplevel_minimized(&self, _window_id: u64) {}
    fn on_toplevel_closed(&self, window_id: u64);
    fn on_clipboard_changed(&self, _text: &str) {}
    fn on_cursor_changed(
        &self,
        _window_id: u64,
        _width: i32,
        _height: i32,
        _hotspot_x: i32,
        _hotspot_y: i32,
        _argb_pixels: &[u8],
    ) {
    }
}

pub enum UiCommand {
    AttachSurface {
        window_id: u64,
        window: NativeWindow,
        width: i32,
        height: i32,
    },
    DetachSurface {
        window_id: u64,
    },
    ResizeWindow {
        window_id: u64,
        width: i32,
        height: i32,
    },
    CloseWindow {
        window_id: u64,
    },
    SetFocus {
        window_id: u64,
        focused: bool,
    },
    Touch {
        window_id: u64,
        action: i32,
        pointer_id: i32,
        x: f64,
        y: f64,
    },
    Pointer {
        window_id: u64,
        action: i32,
        x: f64,
        y: f64,
        button: u32,
        scroll_dx: f64,
        scroll_dy: f64,
    },
    Key {
        window_id: u64,
        evdev_keycode: u32,
        pressed: bool,
        mods_depressed: u32,
    },
    SetClipboard {
        text: String,
    },
    VsyncTick,
    Shutdown,
}

pub struct CompositorHandle {
    tx: Sender<UiCommand>,
    wakeup_fd: RawFd,
    socket_path: PathBuf,
    thread: Option<JoinHandle<()>>,
    root_relay: Option<RootRelayHandle>,
}

// SAFETY: `tx` is Send and `wakeup_fd` is only signaled via atomic `eventfd` write.
unsafe impl Send for CompositorHandle {}
unsafe impl Sync for CompositorHandle {}

impl CompositorHandle {
    pub fn start(
        socket_path: PathBuf,
        screen_width: i32,
        screen_height: i32,
        refresh_mhz: i32,
        callback: Arc<dyn WindowEventCallback>,
    ) -> io::Result<Self> {
        if let Some(parent) = socket_path.parent() {
            std::fs::create_dir_all(parent)?;
        }
        let _ = std::fs::remove_file(&socket_path);

        let listener = ListeningSocket::bind_absolute(socket_path.clone())
            .map_err(|e| io::Error::new(io::ErrorKind::Other, format!("bind Wayland socket: {e}")))?;

        let efd = unsafe { libc::eventfd(0, libc::EFD_NONBLOCK | libc::EFD_CLOEXEC) };
        if efd < 0 {
            return Err(io::Error::last_os_error());
        }
        let wakeup_owned = unsafe { OwnedFd::from_raw_fd(efd) };
        let wakeup_raw = wakeup_owned.as_raw_fd();

        let (tx, rx) = mpsc::channel();
        let sock_clone = socket_path.clone();

        let thread = thread::Builder::new()
            .name("lar-wayland-compositor".to_string())
            .spawn(move || {
                run_compositor_loop(
                    listener,
                    wakeup_owned,
                    rx,
                    screen_width.max(320),
                    screen_height.max(320),
                    refresh_mhz,
                    callback,
                );
                HAS_PENDING_FRAME_CALLBACKS.store(false, Ordering::Release);
                let _ = std::fs::remove_file(&sock_clone);
            })?;

        let root_relay = RootRelayHandle::start(socket_path.clone()).ok();
        if let Some(run_dir) = socket_path.parent() {
            ahb::ensure_ahb_sideband_server(&run_dir.join("lar-ahb.sock"));
        }

        Ok(Self {
            tx,
            wakeup_fd: wakeup_raw,
            socket_path,
            thread: Some(thread),
            root_relay,
        })
    }

    pub fn socket_path(&self) -> &Path {
        &self.socket_path
    }

    pub fn send(&self, cmd: UiCommand) {
        let _ = self.tx.send(cmd);
        let val: u64 = 1;
        unsafe {
            libc::write(
                self.wakeup_fd,
                &val as *const u64 as *const libc::c_void,
                std::mem::size_of::<u64>(),
            );
        }
    }

    pub fn shutdown(&mut self) {
        if let Some(mut relay) = self.root_relay.take() {
            relay.shutdown();
        }
        self.send(UiCommand::Shutdown);
        if let Some(handle) = self.thread.take() {
            let _ = handle.join();
        }
    }
}

impl Drop for CompositorHandle {
    fn drop(&mut self) {
        self.shutdown();
    }
}

struct SimpleClientData;
impl ClientData for SimpleClientData {
    fn initialized(&self, _client_id: ClientId) {}
    fn disconnected(&self, _client_id: ClientId, _reason: DisconnectReason) {}
}

struct MmapPool {
    fd: OwnedFd,
    ptr: *mut u8,
    size: usize,
}

unsafe impl Send for MmapPool {}
unsafe impl Sync for MmapPool {}

#[cfg(target_os = "android")]
fn alog(msg: &str) {
    #[link(name = "log")]
    extern "C" {
        fn __android_log_write(prio: libc::c_int, tag: *const libc::c_char, text: *const libc::c_char) -> libc::c_int;
    }
    if let (Ok(t), Ok(m)) = (std::ffi::CString::new("WaylandBridgeNative"), std::ffi::CString::new(msg)) {
        unsafe { __android_log_write(4 /* ANDROID_LOG_INFO */, t.as_ptr(), m.as_ptr()); }
    }
}

#[cfg(not(target_os = "android"))]
fn alog(_msg: &str) {}

impl MmapPool {
    fn new(fd: OwnedFd, size: usize) -> io::Result<Self> {
        let ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                size,
                libc::PROT_READ,
                libc::MAP_SHARED,
                fd.as_raw_fd(),
                0,
            )
        };
        if ptr == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        Ok(Self {
            fd,
            ptr: ptr as *mut u8,
            size,
        })
    }

    fn resize(&mut self, new_size: usize) -> io::Result<()> {
        if new_size <= self.size {
            return Ok(());
        }
        let new_ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                new_size,
                libc::PROT_READ,
                libc::MAP_SHARED,
                self.fd.as_raw_fd(),
                0,
            )
        };
        if new_ptr == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        unsafe {
            libc::munmap(self.ptr as *mut libc::c_void, self.size);
        }
        self.ptr = new_ptr as *mut u8;
        self.size = new_size;
        Ok(())
    }

    fn slice(&self, offset: usize, len: usize) -> Option<&[u8]> {
        let end = offset.checked_add(len)?;
        if end > self.size {
            return None;
        }
        Some(unsafe { std::slice::from_raw_parts(self.ptr.add(offset), len) })
    }
}

impl Drop for MmapPool {
    fn drop(&mut self) {
        unsafe {
            libc::munmap(self.ptr as *mut libc::c_void, self.size);
        }
    }
}

#[derive(Clone)]
struct ShmPoolData {
    inner: Arc<Mutex<MmapPool>>,
}

#[derive(Clone)]
struct ShmBufferData {
    pool: Arc<Mutex<MmapPool>>,
    offset: usize,
    width: i32,
    height: i32,
    stride: i32,
    format: ShmPixelFormat,
}

struct DmabufPlane {
    fd: OwnedFd,
    offset: u32,
    stride: u32,
    modifier: u64,
}

struct DmabufBufferData {
    buffer_key: u64,
    plane0: DmabufPlane,
    width: i32,
    height: i32,
    drm_format: u32,
    ahb: Option<Arc<AhbBuffer>>,
}

enum BufferBacking {
    Shm(ShmBufferData),
    Dmabuf(DmabufBufferData),
}

#[derive(Default)]
struct DmabufParamsState {
    plane0: Option<DmabufPlane>,
}

struct SurfaceState {
    surface_key: u64,
    pending_buffer: Option<wl_buffer::WlBuffer>,
    has_pending_buffer: bool,
    has_damage: bool,
    pending_damage: Option<DamageRect>,
    last_damage: Option<DamageRect>,
    flip_y: bool,
    current_buffer: Option<wl_buffer::WlBuffer>,
    pending_callbacks: Vec<wl_callback::WlCallback>,
    window_id: Option<u64>,
    popup_id: Option<u64>,
    subsurface_id: Option<ObjectId>,
}

impl Default for SurfaceState {
    fn default() -> Self {
        Self {
            surface_key: 0,
            pending_buffer: None,
            has_pending_buffer: false,
            has_damage: false,
            pending_damage: None,
            last_damage: None,
            flip_y: false,
            current_buffer: None,
            pending_callbacks: Vec::new(),
            window_id: None,
            popup_id: None,
            subsurface_id: None,
        }
    }
}

struct SubsurfaceState {
    surface: wl_surface::WlSurface,
    parent_surface_id: ObjectId,
    x: i32,
    y: i32,
}

#[derive(Clone, Debug, Default)]
struct PositionerState {
    width: i32,
    height: i32,
    anchor_x: i32,
    anchor_y: i32,
    anchor_w: i32,
    anchor_h: i32,
    anchor: u32,
    gravity: u32,
    offset_x: i32,
    offset_y: i32,
}

impl PositionerState {
    fn compute_rect(&self, parent_w: i32, parent_h: i32) -> (i32, i32, i32, i32) {
        let w = self.width.max(1).min(parent_w.max(1));
        let h = self.height.max(1).min(parent_h.max(1));

        // xdg_positioner::Anchor bit values (1=top, 2=bottom, 3=left, 4=right,
        // 5=top_left, 6=bottom_left, 7=top_right, 8=bottom_right)
        let ax = match self.anchor {
            3 | 5 | 6 => self.anchor_x,
            4 | 7 | 8 => self.anchor_x + self.anchor_w,
            _ => self.anchor_x + self.anchor_w / 2,
        };
        let ay = match self.anchor {
            1 | 5 | 7 => self.anchor_y,
            2 | 6 | 8 => self.anchor_y + self.anchor_h,
            _ => self.anchor_y + self.anchor_h / 2,
        };

        // Gravity determines which direction from anchor the popup grows.
        let gx = match self.gravity {
            3 | 5 | 6 => ax - w,
            4 | 7 | 8 => ax,
            _ => ax - w / 2,
        };
        let gy = match self.gravity {
            1 | 5 | 7 => ay - h,
            2 | 6 | 8 => ay,
            _ => ay - h / 2,
        };

        let mut x = gx + self.offset_x;
        let mut y = gy + self.offset_y;
        if x + w > parent_w {
            x = (parent_w - w).max(0);
        }
        if y + h > parent_h {
            y = (parent_h - h).max(0);
        }
        if x < 0 {
            x = 0;
        }
        if y < 0 {
            y = 0;
        }
        (x, y, w, h)
    }
}

struct PopupState {
    parent_window_id: u64,
    surface: wl_surface::WlSurface,
    xdg_surface: xdg_surface::XdgSurface,
    xdg_popup: xdg_popup::XdgPopup,
    x: i32,
    y: i32,
    width: i32,
    height: i32,
    geom_x: i32,
    geom_y: i32,
    configured: bool,
    grabbed: bool,
}

struct ToplevelState {
    surface: wl_surface::WlSurface,
    xdg_surface: xdg_surface::XdgSurface,
    xdg_toplevel: xdg_toplevel::XdgToplevel,
    title: String,
    app_id: String,
    width: i32,
    height: i32,
    initial_configure_sent: bool,
    announced_to_android: bool,
    native_window: Option<NativeWindow>,
    last_buffer: Option<wl_buffer::WlBuffer>,
}

struct CursorInfo {
    surface_id: ObjectId,
    hotspot_x: i32,
    hotspot_y: i32,
}

struct CompositorState {
    start_time: Instant,
    next_window_id: u64,
    next_popup_id: u64,
    next_buffer_key: u64,
    next_surface_key: u64,
    next_serial: u32,
    screen_width: i32,
    screen_height: i32,
    refresh_mhz: i32,
    frame_interval_us: u64,
    callback: Arc<dyn WindowEventCallback>,
    surfaces: HashMap<ObjectId, SurfaceState>,
    buffers: HashMap<ObjectId, BufferBacking>,
    dmabuf_params: HashMap<ObjectId, DmabufParamsState>,
    xdg_surface_to_wl: HashMap<ObjectId, wl_surface::WlSurface>,
    xdg_surface_to_window: HashMap<ObjectId, u64>,
    xdg_surface_to_popup: HashMap<ObjectId, u64>,
    positioners: HashMap<ObjectId, PositionerState>,
    popups: HashMap<u64, PopupState>,
    popup_order: Vec<u64>,
    popup_obj_to_id: HashMap<ObjectId, u64>,
    subsurfaces: HashMap<ObjectId, SubsurfaceState>,
    subsurface_order: Vec<ObjectId>,
    frame_callbacks: Vec<wl_callback::WlCallback>,
    last_frame_tick: Instant,
    toplevel_to_window: HashMap<ObjectId, u64>,
    windows: HashMap<u64, ToplevelState>,
    outputs: Vec<wl_output::WlOutput>,
    keyboards: Vec<wl_keyboard::WlKeyboard>,
    pointers: Vec<wl_pointer::WlPointer>,
    touches: Vec<wl_touch::WlTouch>,
    data_devices: Vec<wl_data_device::WlDataDevice>,
    data_source_mimes: HashMap<ObjectId, Vec<String>>,
    clipboard_text: Option<String>,
    cursor: Option<CursorInfo>,
    focused_window: Option<u64>,
    pointer_window: Option<u64>,
    pointer_surface: Option<wl_surface::WlSurface>,
    touch_targets: HashMap<i32, (wl_surface::WlSurface, f64, f64)>,
}

impl CompositorState {
    fn new(
        screen_width: i32,
        screen_height: i32,
        refresh_mhz: i32,
        callback: Arc<dyn WindowEventCallback>,
    ) -> Self {
        let clamped_mhz = refresh_mhz.clamp(30_000, 240_000);
        // 1e9 / mHz = exact frame period in microseconds (e.g., 120_000 mHz -> 8_333 us)
        let frame_interval_us = (1_000_000_000u64 / clamped_mhz as u64).max(4_000);
        Self {
            start_time: Instant::now(),
            next_window_id: 1,
            next_popup_id: 1,
            next_buffer_key: 1,
            next_surface_key: 1,
            next_serial: 1,
            screen_width,
            screen_height,
            refresh_mhz: clamped_mhz,
            frame_interval_us,
            callback,
            surfaces: HashMap::new(),
            buffers: HashMap::new(),
            dmabuf_params: HashMap::new(),
            xdg_surface_to_wl: HashMap::new(),
            xdg_surface_to_window: HashMap::new(),
            xdg_surface_to_popup: HashMap::new(),
            positioners: HashMap::new(),
            popups: HashMap::new(),
            popup_order: Vec::new(),
            popup_obj_to_id: HashMap::new(),
            subsurfaces: HashMap::new(),
            subsurface_order: Vec::new(),
            frame_callbacks: Vec::new(),
            last_frame_tick: Instant::now(),
            toplevel_to_window: HashMap::new(),
            windows: HashMap::new(),
            outputs: Vec::new(),
            keyboards: Vec::new(),
            pointers: Vec::new(),
            touches: Vec::new(),
            data_devices: Vec::new(),
            data_source_mimes: HashMap::new(),
            clipboard_text: None,
            cursor: None,
            focused_window: None,
            pointer_window: None,
            pointer_surface: None,
            touch_targets: HashMap::new(),
        }
    }

    fn next_serial(&mut self) -> u32 {
        let s = self.next_serial;
        self.next_serial = self.next_serial.wrapping_add(1);
        s
    }

    fn now_ms(&self) -> u32 {
        self.start_time.elapsed().as_millis() as u32
    }

    fn send_configure(&mut self, window_id: u64) {
        let serial = self.next_serial();
        if let Some(win) = self.windows.get_mut(&window_id) {
            let mut states = Vec::with_capacity(8);
            states.extend_from_slice(&(xdg_toplevel::State::Maximized as u32).to_ne_bytes());
            states.extend_from_slice(&(xdg_toplevel::State::Activated as u32).to_ne_bytes());
            win.xdg_toplevel.configure(win.width, win.height, states);
            win.xdg_surface.configure(serial);
            win.initial_configure_sent = true;
        }
    }

    fn publish_cursor_bitmap(&self) {
        let Some(win_id) = self.pointer_window.or(self.focused_window) else {
            return;
        };
        let Some(ref cur) = self.cursor else {
            self.callback.on_cursor_changed(win_id, 0, 0, 0, 0, &[]);
            return;
        };
        let Some(surf) = self.surfaces.get(&cur.surface_id) else {
            return;
        };
        let Some(ref buf) = surf.current_buffer else {
            return;
        };
        let Some(BufferBacking::Shm(info)) = self.buffers.get(&buf.id()) else {
            return;
        };
        if info.width <= 0 || info.height <= 0 || info.width > 256 || info.height > 256 {
            return;
        }
        let Ok(pool) = info.pool.lock() else {
            return;
        };
        let byte_len = (info.height as usize).saturating_mul(info.stride as usize);
        let Some(src) = pool.slice(info.offset, byte_len) else {
            return;
        };
        // Convert wl_shm cursor buffer into packed RGBA_8888 bytes for Android Bitmap.
        let w = info.width as usize;
        let h = info.height as usize;
        let stride = info.stride as usize;
        let mut rgba = vec![0u8; w * h * 4];
        for y in 0..h {
            let srow = &src[y * stride..y * stride + w * 4];
            let drow = &mut rgba[y * w * 4..(y + 1) * w * 4];
            match info.format {
                ShmPixelFormat::Argb8888 => {
                    for (s, d) in srow.chunks_exact(4).zip(drow.chunks_exact_mut(4)) {
                        d[0] = s[2];
                        d[1] = s[1];
                        d[2] = s[0];
                        d[3] = s[3];
                    }
                }
                ShmPixelFormat::Xrgb8888 => {
                    for (s, d) in srow.chunks_exact(4).zip(drow.chunks_exact_mut(4)) {
                        d[0] = s[2];
                        d[1] = s[1];
                        d[2] = s[0];
                        d[3] = 0xff;
                    }
                }
                ShmPixelFormat::Abgr8888 => drow.copy_from_slice(srow),
                ShmPixelFormat::Xbgr8888 => {
                    for (s, d) in srow.chunks_exact(4).zip(drow.chunks_exact_mut(4)) {
                        d[0] = s[0];
                        d[1] = s[1];
                        d[2] = s[2];
                        d[3] = 0xff;
                    }
                }
            }
        }
        self.callback.on_cursor_changed(
            win_id,
            info.width,
            info.height,
            cur.hotspot_x,
            cur.hotspot_y,
            &rgba,
        );
    }

    fn resolve_window_for_surface(&self, mut sid: ObjectId) -> Option<u64> {
        for _ in 0..8 {
            let s = self.surfaces.get(&sid)?;
            if let Some(wid) = s.window_id {
                return Some(wid);
            }
            if let Some(pid) = s.popup_id {
                return self.popups.get(&pid).map(|p| p.parent_window_id);
            }
            if let Some(ref sub_id) = s.subsurface_id {
                if let Some(sub) = self.subsurfaces.get(sub_id) {
                    sid = sub.parent_surface_id.clone();
                    continue;
                }
            }
            break;
        }
        None
    }

    fn collect_subsurfaces_recursive(
        &self,
        parent_sid: &ObjectId,
        base_x: i32,
        base_y: i32,
        depth: usize,
        out: &mut Vec<(ObjectId, i32, i32)>,
    ) {
        if depth >= 8 {
            return;
        }
        for sub_id in &self.subsurface_order {
            let Some(sub) = self.subsurfaces.get(sub_id) else {
                continue;
            };
            if sub.parent_surface_id == *parent_sid {
                let sid = sub.surface.id();
                let sx = base_x.saturating_add(sub.x);
                let sy = base_y.saturating_add(sub.y);
                out.push((sid.clone(), sx, sy));
                self.collect_subsurfaces_recursive(&sid, sx, sy, depth + 1, out);
            }
        }
    }

    fn collect_overlay_specs(&self, window_id: u64) -> Vec<(ObjectId, i32, i32)> {
        let mut specs = Vec::new();
        // 1. Recursive child wl_subsurfaces (handles nested trees like Firefox
        //    GTK3 toplevel -> MozContainer subsurface -> WebRender EGL subsurface).
        if let Some(win) = self.windows.get(&window_id) {
            let root_sid = win.surface.id();
            self.collect_subsurfaces_recursive(&root_sid, 0, 0, 0, &mut specs);
        }
        // 2. Active xdg_popups (menus, dropdowns, tooltips) rendered on top of subsurfaces,
        //    including any child wl_subsurfaces (Firefox WebRender renders popup menus
        //    into a child EGL subsurface attached to the xdg_popup surface).
        for &pid in &self.popup_order {
            let Some(popup) = self.popups.get(&pid) else {
                continue;
            };
            if popup.parent_window_id != window_id {
                continue;
            }
            let px = popup.x - popup.geom_x;
            let py = popup.y - popup.geom_y;
            let psid = popup.surface.id();
            specs.push((psid.clone(), px, py));
            self.collect_subsurfaces_recursive(&psid, px, py, 0, &mut specs);
        }
        specs
    }

    fn flush_frame_callbacks_now(&mut self) {
        if self.frame_callbacks.is_empty() {
            HAS_PENDING_FRAME_CALLBACKS.store(false, Ordering::Release);
            return;
        }
        self.last_frame_tick = Instant::now();
        let now = self.now_ms();
        let cbs = std::mem::take(&mut self.frame_callbacks);
        HAS_PENDING_FRAME_CALLBACKS.store(false, Ordering::Release);
        for cb in cbs {
            cb.done(now);
        }
    }

    fn flush_paced_frame_callbacks(&mut self) {
        if self.frame_callbacks.is_empty() {
            return;
        }
        // Fallback pacing when Android Choreographer VSync is not driving ticks.
        // Gives hardware Choreographer a 2 ms window to win without racing poll().
        let fallback_us = self.frame_interval_us.saturating_add(2_000);
        if (self.last_frame_tick.elapsed().as_micros() as u64) < fallback_us {
            return;
        }
        self.flush_frame_callbacks_now();
    }

    fn buffer_dimensions(&self, buf: &wl_buffer::WlBuffer) -> Option<(i32, i32)> {
        match self.buffers.get(&buf.id())? {
            BufferBacking::Shm(info) => {
                // Native GLES3 bridge sends 32-byte (8x1) zero-copy AHB token buffers whose
                // true presentation dimensions live inside the 'LARZ'/'AHB1' header.
                if info.width == 8 && info.height == 1 {
                    if let Ok(pool) = info.pool.lock() {
                        if let Some(bytes) = pool.slice(info.offset, 32) {
                            let m0 = u32::from_le_bytes(bytes[0..4].try_into().unwrap());
                            let m1 = u32::from_le_bytes(bytes[4..8].try_into().unwrap());
                            if m0 == 0x5A52_414C && m1 == 0x3142_4841 {
                                let aw = u32::from_le_bytes(bytes[16..20].try_into().unwrap()) as i32;
                                let ah = u32::from_le_bytes(bytes[20..24].try_into().unwrap()) as i32;
                                if aw > 0 && ah > 0 {
                                    return Some((aw, ah));
                                }
                            }
                        }
                    }
                }
                Some((info.width, info.height))
            }
            BufferBacking::Dmabuf(db) => Some((db.width, db.height)),
        }
    }

    fn find_primary_subsurface_buffer(
        &self,
        window_id: u64,
    ) -> Option<(ObjectId, wl_buffer::WlBuffer, Option<DamageRect>)> {
        let win = self.windows.get(&window_id)?;
        let mut specs = Vec::new();
        // Only walk subsurfaces of the main toplevel (never transient xdg_popup subsurfaces).
        self.collect_subsurfaces_recursive(&win.surface.id(), 0, 0, 0, &mut specs);
        let mut best: Option<(i64, ObjectId, wl_buffer::WlBuffer, Option<DamageRect>)> = None;
        for (sid, _ox, _oy) in specs {
            let Some(surf) = self.surfaces.get(&sid) else {
                continue;
            };
            // Only promote real subsurfaces (not transient popups).
            if surf.subsurface_id.is_none() {
                continue;
            }
            let Some(ref buf) = surf.current_buffer else {
                continue;
            };
            let Some((w, h)) = self.buffer_dimensions(buf) else {
                continue;
            };
            if w <= 2 || h <= 2 {
                continue;
            }
            let area = (w as i64) * (h as i64);
            if best.as_ref().map(|b| area > b.0).unwrap_or(true) {
                best = Some((area, sid, buf.clone(), surf.last_damage));
            }
        }
        best.map(|(_, sid, buf, dmg)| (sid, buf, dmg))
    }

    fn present_window_latest(&self, window_id: u64) {
        let main_buf = self
            .windows
            .get(&window_id)
            .and_then(|w| w.last_buffer.clone());
        let main_is_dummy = match main_buf.as_ref().and_then(|b| self.buffer_dimensions(b)) {
            Some((w, h)) => w <= 2 || h <= 2,
            None => true,
        };
        if main_is_dummy {
            if let Some((promoted_sid, sub_buf, sub_dmg)) =
                self.find_primary_subsurface_buffer(window_id)
            {
                self.present_buffer_ex(window_id, &sub_buf, sub_dmg, Some(&promoted_sid));
                return;
            }
        }
        if let Some(buf) = main_buf {
            self.present_buffer_ex(window_id, &buf, None, None);
        }
    }

    fn present_buffer(
        &self,
        window_id: u64,
        buffer: &wl_buffer::WlBuffer,
        main_damage: Option<DamageRect>,
    ) {
        if let Some((w, h)) = self.buffer_dimensions(buffer) {
            if w <= 2 || h <= 2 {
                if let Some((promoted_sid, sub_buf, sub_dmg)) =
                    self.find_primary_subsurface_buffer(window_id)
                {
                    self.present_buffer_ex(window_id, &sub_buf, sub_dmg, Some(&promoted_sid));
                    return;
                }
            }
        }
        self.present_buffer_ex(window_id, buffer, main_damage, None);
    }

    fn present_buffer_ex(
        &self,
        window_id: u64,
        buffer: &wl_buffer::WlBuffer,
        main_damage: Option<DamageRect>,
        skip_overlay_sid: Option<&ObjectId>,
    ) {
        let Some(win) = self.windows.get(&window_id) else {
            return;
        };
        let Some(ref native) = win.native_window else {
            return;
        };
        let Some(backing) = self.buffers.get(&buffer.id()) else {
            return;
        };

        // Zero-copy pool lock table: lock each distinct SHM pool ONCE (avoiding both
        // per-frame `to_vec()` heap copies AND self-deadlock if two surfaces share one pool).
        let specs = self.collect_overlay_specs(window_id);
        let mut pool_arcs: Vec<Arc<Mutex<MmapPool>>> = Vec::new();
        let mut register_pool = |arc: &Arc<Mutex<MmapPool>>| -> usize {
            let ptr = Arc::as_ptr(arc);
            if let Some(pos) = pool_arcs.iter().position(|p| Arc::as_ptr(p) == ptr) {
                pos
            } else {
                pool_arcs.push(Arc::clone(arc));
                pool_arcs.len() - 1
            }
        };

        let main_pool_idx = match backing {
            BufferBacking::Shm(info) => Some(register_pool(&info.pool)),
            BufferBacking::Dmabuf(_) => None,
        };

        enum PendingOverlay<'a> {
            Shm {
                surface_key: u64,
                x: i32,
                y: i32,
                info: &'a ShmBufferData,
                pool_idx: usize,
                damage: Option<DamageRect>,
                flip_y: bool,
            },
            Dmabuf {
                surface_key: u64,
                x: i32,
                y: i32,
                db: &'a DmabufBufferData,
            },
        }

        let mut pending_overlays: Vec<PendingOverlay<'_>> = Vec::with_capacity(specs.len());
        for (sid, ox, oy) in &specs {
            if skip_overlay_sid == Some(sid) {
                continue;
            }
            let Some(surf) = self.surfaces.get(sid) else {
                continue;
            };
            let Some(ref obuf) = surf.current_buffer else {
                continue;
            };
            let Some(obacking) = self.buffers.get(&obuf.id()) else {
                continue;
            };
            match obacking {
                BufferBacking::Shm(info) => {
                    let idx = register_pool(&info.pool);
                    pending_overlays.push(PendingOverlay::Shm {
                        surface_key: surf.surface_key,
                        x: *ox,
                        y: *oy,
                        info,
                        pool_idx: idx,
                        damage: surf.last_damage,
                        flip_y: surf.flip_y,
                    });
                }
                BufferBacking::Dmabuf(db) => {
                    pending_overlays.push(PendingOverlay::Dmabuf {
                        surface_key: surf.surface_key,
                        x: *ox,
                        y: *oy,
                        db,
                    });
                }
            }
        }

        let mut pool_guards: Vec<std::sync::MutexGuard<'_, MmapPool>> =
            Vec::with_capacity(pool_arcs.len());
        for arc in &pool_arcs {
            match arc.lock() {
                Ok(g) => pool_guards.push(g),
                Err(_) => return,
            }
        }

        let mut overlays: Vec<PopupOverlay<'_>> = Vec::with_capacity(pending_overlays.len());
        for pov in &pending_overlays {
            match pov {
                PendingOverlay::Shm {
                    surface_key,
                    x,
                    y,
                    info,
                    pool_idx,
                    damage,
                    flip_y,
                } => {
                    let byte_len =
                        (info.height.max(0) as usize).saturating_mul(info.stride.max(0) as usize);
                    if let Some(pixels) = pool_guards[*pool_idx].slice(info.offset, byte_len) {
                        let mut ahb_overlay: Option<OverlaySource<'_>> = None;
                        let mut ov_w = info.width;
                        let mut ov_h = info.height;
                        if pixels.len() >= 32 {
                            let m0 = u32::from_le_bytes(pixels[0..4].try_into().unwrap());
                            let m1 = u32::from_le_bytes(pixels[4..8].try_into().unwrap());
                            if m0 == 0x5A52_414C && m1 == 0x3142_4841 {
                                let tok = u64::from_le_bytes(pixels[8..16].try_into().unwrap());
                                let ahb_w =
                                    u32::from_le_bytes(pixels[16..20].try_into().unwrap()) as i32;
                                let ahb_h =
                                    u32::from_le_bytes(pixels[20..24].try_into().unwrap()) as i32;
                                let ahb_flags =
                                    u32::from_le_bytes(pixels[28..32].try_into().unwrap());
                                let is_token_buf = info.width == 8 && info.height == 1;
                                if (ahb_w == info.width && ahb_h == info.height)
                                    || (is_token_buf && ahb_w > 0 && ahb_h > 0)
                                {
                                    if let Some(ahb_buf) = ahb::lookup_ahb_by_token(tok) {
                                        ov_w = ahb_w;
                                        ov_h = ahb_h;
                                        ahb_overlay = Some(OverlaySource::Ahb {
                                            ahb: ahb_buf,
                                            token_id: tok,
                                            flip_y: *flip_y ^ ((ahb_flags & 1) != 0),
                                            opaque: (ahb_flags & 2) != 0,
                                        });
                                    }
                                }
                            }
                        }
                        overlays.push(PopupOverlay {
                            surface_key: *surface_key,
                            x: *x,
                            y: *y,
                            width: ov_w,
                            height: ov_h,
                            source: ahb_overlay.unwrap_or(OverlaySource::Shm {
                                pixels,
                                stride: info.stride,
                                format: info.format,
                                damage: *damage,
                                flip_y: *flip_y,
                            }),
                        });
                    }
                }
                PendingOverlay::Dmabuf {
                    surface_key,
                    x,
                    y,
                    db,
                } => {
                    overlays.push(PopupOverlay {
                        surface_key: *surface_key,
                        x: *x,
                        y: *y,
                        width: db.width,
                        height: db.height,
                        source: OverlaySource::Dmabuf(DmabufPresentInfo {
                            buffer_key: db.buffer_key,
                            fd: db.plane0.fd.as_raw_fd(),
                            width: db.width,
                            height: db.height,
                            offset: db.plane0.offset,
                            stride: db.plane0.stride,
                            drm_format: db.drm_format,
                            modifier: db.plane0.modifier,
                            ahb: db.ahb.clone(),
                        }),
                    });
                }
            }
        }

        match backing {
            BufferBacking::Shm(info) => {
                let Some(pidx) = main_pool_idx else {
                    return;
                };
                let byte_len =
                    (info.height.max(0) as usize).saturating_mul(info.stride.max(0) as usize);
                let main_flip_y = skip_overlay_sid
                    .and_then(|sid| self.surfaces.get(sid))
                    .or_else(|| self.surfaces.get(&win.surface.id()))
                    .map(|s| s.flip_y)
                    .unwrap_or(false);
                if let Some(pixels) = pool_guards[pidx].slice(info.offset, byte_len) {
                    // Check for VirGL zero-copy AHardwareBuffer scanout token ('LARZ'/'AHB1').
                    let mut presented_zero_copy = false;
                    if pixels.len() >= 32 {
                        let m0 = u32::from_le_bytes(pixels[0..4].try_into().unwrap());
                        let m1 = u32::from_le_bytes(pixels[4..8].try_into().unwrap());
                        if m0 == 0x5A52_414C && m1 == 0x3142_4841 {
                            let tok = u64::from_le_bytes(pixels[8..16].try_into().unwrap());
                            let ahb_w = u32::from_le_bytes(pixels[16..20].try_into().unwrap()) as i32;
                            let ahb_h = u32::from_le_bytes(pixels[20..24].try_into().unwrap()) as i32;
                            let ahb_flags = u32::from_le_bytes(pixels[28..32].try_into().unwrap());
                            let is_token_buf = info.width == 8 && info.height == 1;
                            if (ahb_w == info.width && ahb_h == info.height)
                                || (is_token_buf && ahb_w > 0 && ahb_h > 0)
                            {
                                if let Some(ahb_buf) = ahb::lookup_ahb_by_token(tok) {
                                    let ahb_flip_y = (ahb_flags & 1) != 0;
                                    let ahb_opaque = (ahb_flags & 2) != 0;
                                    presented_zero_copy = native.present_ahb_buffer(
                                        &ahb_buf,
                                        tok,
                                        main_flip_y ^ ahb_flip_y,
                                        ahb_opaque,
                                        &overlays,
                                    );
                                }
                            }
                        }
                    }
                    // Fast path: if the first overlay is a full-window zero-copy AHB subsurface
                    // (e.g. Firefox MozContainer WebRender over GTK's transparent shell surface),
                    // promote it directly to primary AHB presentation so we skip uploading the
                    // static 10+ MB GTK background SHM buffer every single frame!
                    if !presented_zero_copy && !overlays.is_empty() {
                        if let OverlaySource::Ahb {
                            ref ahb,
                            token_id,
                            flip_y,
                            opaque,
                        } = overlays[0].source
                        {
                            if overlays[0].x == 0
                                && overlays[0].y == 0
                                && overlays[0].width == info.width
                                && overlays[0].height == info.height
                            {
                                presented_zero_copy = native.present_ahb_buffer(
                                    ahb,
                                    token_id,
                                    flip_y,
                                    opaque,
                                    &overlays[1..],
                                );
                            }
                        }
                    }
                    if !presented_zero_copy {
                        let ok = native.present_shm_buffer(
                            pixels,
                            info.width,
                            info.height,
                            info.stride,
                            info.format,
                            main_damage,
                            main_flip_y,
                            &overlays,
                        );
                        if !ok {
                            alog(&format!(
                                "present_shm_buffer FAILED win={window_id} {}x{} stride={}",
                                info.width, info.height, info.stride
                            ));
                        }
                    }
                } else {
                    alog(&format!(
                        "pool.slice out of range win={window_id} off={} len={byte_len} pool_size={}",
                        info.offset, pool_guards[pidx].size
                    ));
                }
            }
            BufferBacking::Dmabuf(db) => {
                let present = DmabufPresentInfo {
                    buffer_key: db.buffer_key,
                    fd: db.plane0.fd.as_raw_fd(),
                    width: db.width,
                    height: db.height,
                    offset: db.plane0.offset,
                    stride: db.plane0.stride,
                    drm_format: db.drm_format,
                    modifier: db.plane0.modifier,
                    ahb: db.ahb.clone(),
                };
                native.present_dmabuf_buffer(&present, main_damage, &overlays);
            }
        }
    }

    fn window_buffer_size(&self, window_id: u64, win: &ToplevelState) -> (i32, i32) {
        if let Some(ref buf) = win.last_buffer {
            if let Some((w, h)) = self.buffer_dimensions(buf) {
                if w > 2 && h > 2 {
                    return (w, h);
                }
            }
        }
        if let Some((_, sub_buf, _)) = self.find_primary_subsurface_buffer(window_id) {
            if let Some((w, h)) = self.buffer_dimensions(&sub_buf) {
                if w > 0 && h > 0 {
                    return (w, h);
                }
            }
        }
        (win.width.max(1), win.height.max(1))
    }

    fn hit_test_surface(
        &self,
        window_id: u64,
        raw_x: f64,
        raw_y: f64,
    ) -> Option<(wl_surface::WlSurface, f64, f64, bool)> {
        let win = self.windows.get(&window_id)?;
        let (buf_w, buf_h) = self.window_buffer_size(window_id, win);
        let (dst_x, dst_y, dst_w, dst_h) =
            compute_fit_rect(win.width.max(1), win.height.max(1), buf_w, buf_h);
        // Map Android SurfaceView pixels back into exact Linux surface coordinates so
        // touch & mouse clicks align 1:1 even when a fixed-aspect app is letterboxed.
        let x = ((raw_x - dst_x as f64) * (buf_w as f64 / dst_w.max(1) as f64))
            .clamp(0.0, buf_w as f64);
        let y = ((raw_y - dst_y as f64) * (buf_h as f64 / dst_h.max(1) as f64))
            .clamp(0.0, buf_h as f64);

        // Topmost active popup for this window gets first priority if (x, y) lies inside it.
        for &pid in self.popup_order.iter().rev() {
            if let Some(p) = self.popups.get(&pid) {
                if p.parent_window_id != window_id {
                    continue;
                }
                let px = (p.x - p.geom_x) as f64;
                let py = (p.y - p.geom_y) as f64;
                let pw = p.width.max(1) as f64 + (p.geom_x.max(0) * 2) as f64;
                let ph = p.height.max(1) as f64 + (p.geom_y.max(0) * 2) as f64;
                if x >= px && y >= py && x <= px + pw && y <= py + ph {
                    return Some((p.surface.clone(), x - px, y - py, true));
                }
            }
        }
        Some((win.surface.clone(), x, y, false))
    }

    fn dismiss_popups_for_window(&mut self, window_id: u64) -> bool {
        let to_dismiss: Vec<u64> = self
            .popup_order
            .iter()
            .rev()
            .copied()
            .filter(|pid| {
                self.popups
                    .get(pid)
                    .map(|p| p.parent_window_id == window_id)
                    .unwrap_or(false)
            })
            .collect();
        if to_dismiss.is_empty() {
            return false;
        }
        for pid in to_dismiss {
            if let Some(p) = self.popups.get(&pid) {
                p.xdg_popup.popup_done();
            }
            self.remove_popup(pid);
        }
        self.present_window_latest(window_id);
        true
    }

    fn remove_popup(&mut self, popup_id: u64) {
        self.popup_order.retain(|&id| id != popup_id);
        if let Some(p) = self.popups.remove(&popup_id) {
            self.popup_obj_to_id.remove(&p.xdg_popup.id());
            self.xdg_surface_to_popup.remove(&p.xdg_surface.id());
            if let Some(s) = self.surfaces.get_mut(&p.surface.id()) {
                s.popup_id = None;
            }
            if self
                .pointer_surface
                .as_ref()
                .map(|s| s.id() == p.surface.id())
                .unwrap_or(false)
            {
                let serial = self.next_serial();
                for ptr in &self.pointers {
                    if ptr.client() == p.surface.client() {
                        ptr.leave(serial, &p.surface);
                        if ptr.version() >= 5 {
                            ptr.frame();
                        }
                    }
                }
                self.pointer_surface = None;
            }
        }
    }

    fn ensure_pointer_surface(&mut self, target: &wl_surface::WlSurface, lx: f64, ly: f64) {
        let same = self
            .pointer_surface
            .as_ref()
            .map(|s| s.id() == target.id())
            .unwrap_or(false);
        if same {
            return;
        }
        if let Some(old_surf) = self.pointer_surface.take() {
            if old_surf.is_alive() {
                let leave_serial = self.next_serial();
                for ptr in &self.pointers {
                    if ptr.client() == old_surf.client() {
                        ptr.leave(leave_serial, &old_surf);
                        if ptr.version() >= 5 {
                            ptr.frame();
                        }
                    }
                }
            }
        }
        let enter_serial = self.next_serial();
        for ptr in &self.pointers {
            if ptr.client() == target.client() {
                ptr.enter(enter_serial, target, lx, ly);
                if ptr.version() >= 5 {
                    ptr.frame();
                }
            }
        }
        self.pointer_surface = Some(target.clone());
    }

    fn prune_dead_clients(&mut self) {
        let dead_wins: Vec<u64> = self
            .windows
            .iter()
            .filter(|(_, w)| !w.surface.is_alive())
            .map(|(&id, _)| id)
            .collect();
        for wid in dead_wins {
            if let Some(w) = self.windows.remove(&wid) {
                self.toplevel_to_window.remove(&w.xdg_toplevel.id());
                self.xdg_surface_to_window.remove(&w.xdg_surface.id());
                if self.focused_window == Some(wid) {
                    self.focused_window = None;
                }
                if self.pointer_window == Some(wid) {
                    self.pointer_window = None;
                }
                self.callback.on_toplevel_closed(wid);
            }
        }

        let dead_popups: Vec<u64> = self
            .popups
            .iter()
            .filter(|(_, p)| !p.surface.is_alive() || !self.windows.contains_key(&p.parent_window_id))
            .map(|(&id, _)| id)
            .collect();
        for pid in dead_popups {
            self.remove_popup(pid);
        }

        let dead_subs: Vec<ObjectId> = self
            .subsurfaces
            .iter()
            .filter(|(_, s)| !s.surface.is_alive())
            .map(|(id, _)| id.clone())
            .collect();
        for sid in dead_subs {
            self.subsurfaces.remove(&sid);
            self.subsurface_order.retain(|id| id != &sid);
        }

        self.outputs.retain(|r| r.is_alive());
        self.keyboards.retain(|r| r.is_alive());
        self.pointers.retain(|r| r.is_alive());
        self.touches.retain(|r| r.is_alive());
        self.data_devices.retain(|r| r.is_alive());
        if self
            .pointer_surface
            .as_ref()
            .map(|s| !s.is_alive())
            .unwrap_or(false)
        {
            self.pointer_surface = None;
        }
    }

    fn offer_clipboard_to_client(&mut self, dh: &DisplayHandle, client: &Client) {
        if self.clipboard_text.is_none() {
            return;
        }
        for dev in &self.data_devices {
            if dev.client().as_ref() != Some(client) {
                continue;
            }
            let ver = dev.version().min(3);
            if let Ok(offer) =
                client.create_resource::<wl_data_offer::WlDataOffer, _, Self>(dh, ver, ())
            {
                dev.data_offer(&offer);
                offer.offer("text/plain;charset=utf-8".to_string());
                offer.offer("text/plain".to_string());
                offer.offer("UTF8_STRING".to_string());
                dev.selection(Some(&offer));
            }
        }
    }

    fn set_keyboard_focus(&mut self, dh: &DisplayHandle, window_id: Option<u64>) {
        if self.focused_window == window_id {
            return;
        }
        let leave_serial = self.next_serial();
        if let Some(old_id) = self.focused_window {
            if let Some(old_win) = self.windows.get(&old_id) {
                for kb in &self.keyboards {
                    if kb.client() == old_win.surface.client() {
                        kb.leave(leave_serial, &old_win.surface);
                    }
                }
            }
        }
        self.focused_window = window_id;
        let enter_serial = self.next_serial();
        let mut focus_client = None;
        if let Some(new_id) = window_id {
            if let Some(new_win) = self.windows.get(&new_id) {
                focus_client = new_win.surface.client();
                for kb in &self.keyboards {
                    if kb.client() == focus_client {
                        kb.enter(enter_serial, &new_win.surface, Vec::new());
                    }
                }
            }
        }
        if let Some(client) = focus_client {
            self.offer_clipboard_to_client(dh, &client);
        }
    }

    fn handle_ui_command(&mut self, dh: &DisplayHandle, cmd: UiCommand) -> bool {
        match cmd {
            UiCommand::AttachSurface {
                window_id,
                window,
                width,
                height,
            } => {
                let mut replay_buf = None;
                if let Some(win) = self.windows.get_mut(&window_id) {
                    win.native_window = Some(window);
                    if width > 0 && height > 0 {
                        win.width = width;
                        win.height = height;
                    }
                    replay_buf = win.last_buffer.clone();
                }
                self.send_configure(window_id);
                if let Some(buf) = replay_buf {
                    self.present_buffer(window_id, &buf, None);
                }
                self.set_keyboard_focus(dh, Some(window_id));
            }
            UiCommand::DetachSurface { window_id } => {
                if let Some(win) = self.windows.get_mut(&window_id) {
                    win.native_window = None;
                }
            }
            UiCommand::ResizeWindow {
                window_id,
                width,
                height,
            } => {
                if width > 0 && height > 0 {
                    // Track orientation / display geometry updates (e.g. tablet rotation)
                    // so wl_output, new windows, and popup clamping always match current bounds.
                    if width != self.screen_width || height != self.screen_height {
                        self.screen_width = width;
                        self.screen_height = height;
                        self.outputs.retain(|o| o.is_alive());
                        for out in &self.outputs {
                            out.mode(
                                wl_output::Mode::Current | wl_output::Mode::Preferred,
                                width,
                                height,
                                self.refresh_mhz,
                            );
                            if out.version() >= 2 {
                                out.done();
                            }
                        }
                    }
                    if let Some(win) = self.windows.get_mut(&window_id) {
                        if win.width != width || win.height != height {
                            win.width = width;
                            win.height = height;
                            self.send_configure(window_id);
                        }
                    }
                }
            }
            UiCommand::CloseWindow { window_id } => {
                if let Some(win) = self.windows.get(&window_id) {
                    win.xdg_toplevel.close();
                }
            }
            UiCommand::SetFocus { window_id, focused } => {
                if focused {
                    self.set_keyboard_focus(dh, Some(window_id));
                } else if self.focused_window == Some(window_id) {
                    self.set_keyboard_focus(dh, None);
                }
            }
            UiCommand::Touch {
                window_id,
                action,
                pointer_id,
                x,
                y,
            } => {
                let time = self.now_ms();
                let Some((hit_surface, lx, ly, is_popup)) = self.hit_test_surface(window_id, x, y)
                else {
                    return true;
                };
                if action == TOUCH_DOWN {
                    self.set_keyboard_focus(dh, Some(window_id));
                    if !is_popup {
                        // Tap outside any active popup dismisses it cleanly before forwarding.
                        let _ = self.dismiss_popups_for_window(window_id);
                    }
                    self.touch_targets
                        .insert(pointer_id, (hit_surface.clone(), x - lx, y - ly));
                }

                let (target_surface, tx, ty) = match self.touch_targets.get(&pointer_id) {
                    Some((surf, ox, oy)) if surf.is_alive() => (surf.clone(), x - *ox, y - *oy),
                    _ => (hit_surface, lx, ly),
                };
                if action == TOUCH_UP || action == TOUCH_CANCEL {
                    self.touch_targets.remove(&pointer_id);
                }

                // Prefer native wl_touch when the client bound wl_touch (GTK4, foot, Qt6, Firefox).
                // Only synthesize wl_pointer clicks for pointer-only clients that never bound wl_touch,
                // avoiding conflicting dual-input grabs and out-of-order serial warnings.
                let client_has_touch = self
                    .touches
                    .iter()
                    .any(|t| t.is_alive() && t.client() == target_surface.client());

                if client_has_touch {
                    let serial = self.next_serial();
                    for touch in &self.touches {
                        if touch.client() != target_surface.client() {
                            continue;
                        }
                        match action {
                            TOUCH_DOWN => {
                                touch.down(serial, time, &target_surface, pointer_id, tx, ty);
                                touch.frame();
                            }
                            TOUCH_MOVE => {
                                touch.motion(time, pointer_id, tx, ty);
                                touch.frame();
                            }
                            TOUCH_UP => {
                                touch.up(serial, time, pointer_id);
                                touch.frame();
                            }
                            TOUCH_CANCEL => {
                                touch.cancel();
                            }
                            _ => {}
                        }
                    }
                } else if pointer_id == 0 {
                    self.pointer_window = Some(window_id);
                    self.ensure_pointer_surface(&target_surface, tx, ty);
                    let btn_serial = self.next_serial();
                    for ptr in &self.pointers {
                        if ptr.client() != target_surface.client() {
                            continue;
                        }
                        match action {
                            TOUCH_DOWN => {
                                ptr.motion(time, tx, ty);
                                ptr.button(
                                    btn_serial,
                                    time,
                                    0x110, /* BTN_LEFT */
                                    wl_pointer::ButtonState::Pressed,
                                );
                                if ptr.version() >= 5 {
                                    ptr.frame();
                                }
                            }
                            TOUCH_MOVE => {
                                ptr.motion(time, tx, ty);
                                if ptr.version() >= 5 {
                                    ptr.frame();
                                }
                            }
                            TOUCH_UP | TOUCH_CANCEL => {
                                ptr.button(
                                    btn_serial,
                                    time,
                                    0x110, /* BTN_LEFT */
                                    wl_pointer::ButtonState::Released,
                                );
                                if ptr.version() >= 5 {
                                    ptr.frame();
                                }
                            }
                            _ => {}
                        }
                    }
                }
            }
            UiCommand::Pointer {
                window_id,
                action,
                x,
                y,
                button,
                scroll_dx,
                scroll_dy,
            } => {
                let time = self.now_ms();
                let Some((target_surface, lx, ly, is_popup)) =
                    self.hit_test_surface(window_id, x, y)
                else {
                    return true;
                };
                if action == POINTER_BUTTON_DOWN {
                    self.set_keyboard_focus(dh, Some(window_id));
                    if !is_popup && self.dismiss_popups_for_window(window_id) {
                        // Re-enter main window cleanly after dismissing popup.
                    }
                }
                self.pointer_window = Some(window_id);
                self.ensure_pointer_surface(&target_surface, lx, ly);
                let serial = self.next_serial();
                for ptr in &self.pointers {
                    if ptr.client() != target_surface.client() {
                        continue;
                    }
                    match action {
                        POINTER_MOVE => {
                            ptr.motion(time, lx, ly);
                            if ptr.version() >= 5 {
                                ptr.frame();
                            }
                        }
                        POINTER_BUTTON_DOWN => {
                            ptr.motion(time, lx, ly);
                            ptr.button(
                                serial,
                                time,
                                button,
                                wl_pointer::ButtonState::Pressed,
                            );
                            if ptr.version() >= 5 {
                                ptr.frame();
                            }
                        }
                        POINTER_BUTTON_UP => {
                            ptr.motion(time, lx, ly);
                            ptr.button(
                                serial,
                                time,
                                button,
                                wl_pointer::ButtonState::Released,
                            );
                            if ptr.version() >= 5 {
                                ptr.frame();
                            }
                        }
                        POINTER_SCROLL => {
                            if scroll_dy.abs() > 0.01 {
                                ptr.axis(time, wl_pointer::Axis::VerticalScroll, scroll_dy);
                            }
                            if scroll_dx.abs() > 0.01 {
                                ptr.axis(time, wl_pointer::Axis::HorizontalScroll, scroll_dx);
                            }
                            if ptr.version() >= 5 {
                                ptr.frame();
                            }
                        }
                        _ => {}
                    }
                }
            }
            UiCommand::Key {
                window_id,
                evdev_keycode,
                pressed,
                mods_depressed,
            } => {
                if pressed && evdev_keycode == 1 /* KEY_ESC */ {
                    let _ = self.dismiss_popups_for_window(window_id);
                }
                self.set_keyboard_focus(dh, Some(window_id));
                let time = self.now_ms();
                let mod_serial = self.next_serial();
                let key_serial = self.next_serial();
                let Some(surface) = self.windows.get(&window_id).map(|w| w.surface.clone()) else {
                    return true;
                };
                let state = if pressed {
                    wl_keyboard::KeyState::Pressed
                } else {
                    wl_keyboard::KeyState::Released
                };
                for kb in &self.keyboards {
                    if kb.client() != surface.client() {
                        continue;
                    }
                    kb.modifiers(mod_serial, mods_depressed, 0, 0, 0);
                    kb.key(key_serial, time, evdev_keycode, state);
                }
            }
            UiCommand::SetClipboard { text } => {
                self.clipboard_text = Some(text);
                let focus_client = self
                    .focused_window
                    .and_then(|id| self.windows.get(&id))
                    .and_then(|w| w.surface.client());
                if let Some(client) = focus_client {
                    self.offer_clipboard_to_client(dh, &client);
                }
            }
            UiCommand::VsyncTick => {
                self.flush_frame_callbacks_now();
            }
            UiCommand::Shutdown => return false,
        }
        true
    }
}

fn run_compositor_loop(
    listener: ListeningSocket,
    wakeup_fd: OwnedFd,
    rx: Receiver<UiCommand>,
    screen_width: i32,
    screen_height: i32,
    refresh_mhz: i32,
    callback: Arc<dyn WindowEventCallback>,
) {
    let mut display: Display<CompositorState> = match Display::new() {
        Ok(d) => d,
        Err(_) => return,
    };
    let mut dh = display.handle();

    dh.create_global::<CompositorState, wl_compositor::WlCompositor, _>(5, ());
    dh.create_global::<CompositorState, wl_subcompositor::WlSubcompositor, _>(1, ());
    dh.create_global::<CompositorState, wp_viewporter::WpViewporter, _>(1, ());
    dh.create_global::<CompositorState, wl_shm::WlShm, _>(1, ());
    dh.create_global::<CompositorState, zwp_linux_dmabuf_v1::ZwpLinuxDmabufV1, _>(3, ());
    dh.create_global::<CompositorState, xdg_wm_base::XdgWmBase, _>(3, ());
    dh.create_global::<CompositorState, wl_output::WlOutput, _>(3, ());
    dh.create_global::<CompositorState, wl_seat::WlSeat, _>(7, ());
    dh.create_global::<CompositorState, wl_data_device_manager::WlDataDeviceManager, _>(3, ());

    let mut state = CompositorState::new(screen_width, screen_height, refresh_mhz, callback);

    let listen_raw = listener.as_raw_fd();
    let display_raw = display.backend().poll_fd().as_raw_fd();
    let wakeup_raw = wakeup_fd.as_raw_fd();

    let mut running = true;
    while running {
        let _ = display.flush_clients();

        let mut pfds = [
            libc::pollfd {
                fd: listen_raw,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: display_raw,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: wakeup_raw,
                events: libc::POLLIN,
                revents: 0,
            },
        ];

        let poll_timeout = if state.frame_callbacks.is_empty() {
            50
        } else {
            let fallback_us = state.frame_interval_us.saturating_add(2_000);
            let elapsed_us = state.last_frame_tick.elapsed().as_micros() as u64;
            let rem_ms = fallback_us.saturating_sub(elapsed_us) / 1_000;
            (rem_ms as i32).clamp(1, 16)
        };
        let rc = unsafe { libc::poll(pfds.as_mut_ptr(), pfds.len() as libc::nfds_t, poll_timeout) };
        if rc < 0 {
            let err = io::Error::last_os_error();
            if err.raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            break;
        }

        if (pfds[0].revents & libc::POLLIN) != 0 {
            while let Ok(Some(stream)) = listener.accept() {
                let _ = dh.insert_client(stream, Arc::new(SimpleClientData));
            }
        }

        if (pfds[2].revents & libc::POLLIN) != 0 {
            let mut drain: u64 = 0;
            unsafe {
                libc::read(
                    wakeup_raw,
                    &mut drain as *mut u64 as *mut libc::c_void,
                    std::mem::size_of::<u64>(),
                );
            }
        }

        while let Ok(cmd) = rx.try_recv() {
            if !state.handle_ui_command(&dh, cmd) {
                running = false;
                break;
            }
        }

        if let Err(e) = display.dispatch_clients(&mut state) {
            alog(&format!("dispatch_clients error: {e}"));
        }
        state.flush_paced_frame_callbacks();
        state.prune_dead_clients();
        if let Err(e) = display.flush_clients() {
            alog(&format!("flush_clients error: {e}"));
        }
    }
}

// ---------- Wayland Global & Object Dispatch implementations ----------

impl GlobalDispatch<wl_compositor::WlCompositor, ()> for CompositorState {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<wl_compositor::WlCompositor>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        data_init.init(resource, ());
    }
}

impl Dispatch<wl_compositor::WlCompositor, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        _resource: &wl_compositor::WlCompositor,
        request: wl_compositor::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_compositor::Request::CreateSurface { id } => {
                let surf = data_init.init(id, ());
                let skey = state.next_surface_key;
                state.next_surface_key += 1;
                state.surfaces.insert(
                    surf.id(),
                    SurfaceState {
                        surface_key: skey,
                        ..SurfaceState::default()
                    },
                );
            }
            wl_compositor::Request::CreateRegion { id } => {
                data_init.init(id, ());
            }
            _ => {}
        }
    }
}

impl GlobalDispatch<wl_subcompositor::WlSubcompositor, ()> for CompositorState {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<wl_subcompositor::WlSubcompositor>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        data_init.init(resource, ());
    }
}

impl Dispatch<wl_subcompositor::WlSubcompositor, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        _resource: &wl_subcompositor::WlSubcompositor,
        request: wl_subcompositor::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        if let wl_subcompositor::Request::GetSubsurface {
            id,
            surface,
            parent,
        } = request
        {
            let sub = data_init.init(id, ());
            let sub_id = sub.id();
            if let Some(s) = state.surfaces.get_mut(&surface.id()) {
                s.subsurface_id = Some(sub_id.clone());
            }
            state.subsurface_order.push(sub_id.clone());
            state.subsurfaces.insert(
                sub_id,
                SubsurfaceState {
                    surface,
                    parent_surface_id: parent.id(),
                    x: 0,
                    y: 0,
                },
            );
        }
    }
}

impl Dispatch<wl_subsurface::WlSubsurface, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &wl_subsurface::WlSubsurface,
        request: wl_subsurface::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_subsurface::Request::SetPosition { x, y } => {
                if let Some(sub) = state.subsurfaces.get_mut(&resource.id()) {
                    sub.x = x;
                    sub.y = y;
                }
            }
            wl_subsurface::Request::Destroy => {
                let sid = resource.id();
                state.subsurface_order.retain(|id| id != &sid);
                if let Some(sub) = state.subsurfaces.remove(&sid) {
                    if let Some(s) = state.surfaces.get_mut(&sub.surface.id()) {
                        s.subsurface_id = None;
                    }
                    if let Some(win_id) = state.resolve_window_for_surface(sub.parent_surface_id) {
                        state.present_window_latest(win_id);
                    }
                }
            }
            _ => {}
        }
    }
}

impl Dispatch<wl_region::WlRegion, ()> for CompositorState {
    fn request(
        _state: &mut Self,
        _client: &Client,
        _resource: &wl_region::WlRegion,
        _request: wl_region::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
    }
}

impl Dispatch<wl_callback::WlCallback, ()> for CompositorState {
    fn request(
        _state: &mut Self,
        _client: &Client,
        _resource: &wl_callback::WlCallback,
        _request: wl_callback::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
    }
}

impl Dispatch<wl_surface::WlSurface, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        surface: &wl_surface::WlSurface,
        request: wl_surface::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_surface::Request::Attach { buffer, .. } => {
                if let Some(s) = state.surfaces.get_mut(&surface.id()) {
                    s.pending_buffer = buffer;
                    s.has_pending_buffer = true;
                }
            }
            wl_surface::Request::SetBufferTransform { transform } => {
                if let Some(s) = state.surfaces.get_mut(&surface.id()) {
                    s.flip_y = matches!(transform, WEnum::Value(wl_output::Transform::Flipped180));
                }
            }
            wl_surface::Request::Damage {
                x,
                y,
                width,
                height,
            }
            | wl_surface::Request::DamageBuffer {
                x,
                y,
                width,
                height,
            } => {
                if let Some(s) = state.surfaces.get_mut(&surface.id()) {
                    s.has_damage = true;
                    if width > 0 && height > 0 {
                        let rect = DamageRect {
                            x,
                            y,
                            width,
                            height,
                        };
                        s.pending_damage = Some(match s.pending_damage {
                            Some(prev) => prev.union(rect),
                            None => rect,
                        });
                    }
                }
            }
            wl_surface::Request::Frame { callback } => {
                let cb = data_init.init(callback, ());
                if let Some(s) = state.surfaces.get_mut(&surface.id()) {
                    s.pending_callbacks.push(cb);
                }
            }
            wl_surface::Request::Commit => {
                let (
                    window_id,
                    popup_id,
                    subsurface_id,
                    has_new_buf,
                    has_damage,
                    commit_damage,
                    committed_buf,
                    callbacks,
                ) = {
                    let Some(s) = state.surfaces.get_mut(&surface.id()) else {
                        return;
                    };
                    let new_buf = s.has_pending_buffer;
                    let buf_changed = if new_buf {
                        s.has_pending_buffer = false;
                        let prev_id = s.current_buffer.as_ref().map(|b| b.id());
                        s.current_buffer = s.pending_buffer.take();
                        let next_id = s.current_buffer.as_ref().map(|b| b.id());
                        prev_id != next_id
                    } else {
                        false
                    };
                    let dmg = s.has_damage;
                    s.has_damage = false;
                    // If a different wl_buffer was attached (double/triple-buffered client),
                    // upload full buffer when no damage was provided; otherwise use dirty rect.
                    let rect = if buf_changed {
                        let _ = s.pending_damage.take();
                        None
                    } else {
                        s.pending_damage.take()
                    };
                    s.last_damage = rect;
                    let cbs = std::mem::take(&mut s.pending_callbacks);
                    (
                        s.window_id,
                        s.popup_id,
                        s.subsurface_id.clone(),
                        new_buf,
                        dmg,
                        rect,
                        s.current_buffer.clone(),
                        cbs,
                    )
                };

                if let Some(win_id) = window_id {
                    let (need_initial_cfg, need_announce, title, app_id) = {
                        if let Some(win) = state.windows.get_mut(&win_id) {
                            if has_new_buf {
                                win.last_buffer = committed_buf.clone();
                            }
                            let cfg = !win.initial_configure_sent;
                            let ann = !win.announced_to_android;
                            if ann {
                                win.announced_to_android = true;
                            }
                            (cfg, ann, win.title.clone(), win.app_id.clone())
                        } else {
                            (false, false, String::new(), String::new())
                        }
                    };

                    if need_initial_cfg {
                        state.send_configure(win_id);
                    }
                    if need_announce {
                        state.callback.on_toplevel_created(win_id, &title, &app_id);
                    }
                    if let Some(ref buf) = committed_buf {
                        if has_new_buf || has_damage {
                            state.present_buffer(win_id, buf, commit_damage);
                        }
                        // Release each newly attached buffer ONCE after synchronous upload.
                        if has_new_buf {
                            buf.release();
                        }
                    }
                } else if let Some(pid) = popup_id {
                    let parent_win = if let Some(p) = state.popups.get_mut(&pid) {
                        if !p.configured {
                            p.configured = true;
                            let (px, py, pw, ph) = (p.x, p.y, p.width, p.height);
                            let xdg_pop = p.xdg_popup.clone();
                            let xdg_surf = p.xdg_surface.clone();
                            let pwin = p.parent_window_id;
                            let serial = state.next_serial();
                            xdg_pop.configure(px, py, pw, ph);
                            xdg_surf.configure(serial);
                            Some(pwin)
                        } else {
                            Some(p.parent_window_id)
                        }
                    } else {
                        None
                    };
                    if let Some(pwin) = parent_win {
                        if has_new_buf || has_damage {
                            state.present_window_latest(pwin);
                        }
                        if has_new_buf {
                            if let Some(ref buf) = committed_buf {
                                buf.release();
                            }
                        }
                    }
                } else if let Some(ref sub_id) = subsurface_id {
                    let parent_win = state
                        .subsurfaces
                        .get(sub_id)
                        .and_then(|sub| state.resolve_window_for_surface(sub.parent_surface_id.clone()));
                    if let Some(pwin) = parent_win {
                        if has_new_buf || has_damage {
                            state.present_window_latest(pwin);
                        }
                    }
                    if has_new_buf {
                        if let Some(ref buf) = committed_buf {
                            buf.release();
                        }
                    }
                } else if state
                    .cursor
                    .as_ref()
                    .map(|c| c.surface_id == surface.id())
                    .unwrap_or(false)
                {
                    state.publish_cursor_bitmap();
                    if has_new_buf {
                        if let Some(ref buf) = committed_buf {
                            buf.release();
                        }
                    }
                }

                // Pace wl_surface.frame() callbacks to the display's native refresh rate
                // (driven by Android Choreographer VSync, with microsecond timer fallback).
                if !callbacks.is_empty() {
                    if (state.last_frame_tick.elapsed().as_micros() as u64)
                        >= state.frame_interval_us
                    {
                        state.last_frame_tick = Instant::now();
                        let now = state.now_ms();
                        for cb in callbacks {
                            cb.done(now);
                        }
                    } else {
                        state.frame_callbacks.extend(callbacks);
                        HAS_PENDING_FRAME_CALLBACKS.store(true, Ordering::Release);
                    }
                }
            }
            wl_surface::Request::Destroy => {
                if let Some(s) = state.surfaces.remove(&surface.id()) {
                    for win in state.windows.values() {
                        if let Some(ref nw) = win.native_window {
                            nw.evict_overlay_surface(s.surface_key);
                        }
                    }
                    if let Some(pid) = s.popup_id {
                        let parent_win = state.popups.get(&pid).map(|p| p.parent_window_id);
                        state.remove_popup(pid);
                        if let Some(pwin) = parent_win {
                            state.present_window_latest(pwin);
                        }
                    }
                    if let Some(sub_id) = s.subsurface_id {
                        state.subsurface_order.retain(|id| id != &sub_id);
                        if let Some(sub) = state.subsurfaces.remove(&sub_id) {
                            if let Some(pwin) =
                                state.resolve_window_for_surface(sub.parent_surface_id)
                            {
                                state.present_window_latest(pwin);
                            }
                        }
                    }
                }
            }
            _ => {}
        }
    }
}

impl GlobalDispatch<wl_shm::WlShm, ()> for CompositorState {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<wl_shm::WlShm>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        let shm = data_init.init(resource, ());
        shm.format(wl_shm::Format::Argb8888);
        shm.format(wl_shm::Format::Xrgb8888);
        shm.format(wl_shm::Format::Abgr8888);
        shm.format(wl_shm::Format::Xbgr8888);
    }
}

impl Dispatch<wl_shm::WlShm, ()> for CompositorState {
    fn request(
        _state: &mut Self,
        _client: &Client,
        _resource: &wl_shm::WlShm,
        request: wl_shm::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        if let wl_shm::Request::CreatePool { id, fd, size } = request {
            if size > 0 {
                match MmapPool::new(fd, size as usize) {
                    Ok(pool) => {
                        data_init.init(
                            id,
                            ShmPoolData {
                                inner: Arc::new(Mutex::new(pool)),
                            },
                        );
                    }
                    Err(e) => {
                        alog(&format!("wl_shm CreatePool mmap(size={size}) FAILED: {e}"));
                    }
                }
            }
        }
    }
}

impl Dispatch<wl_shm_pool::WlShmPool, ShmPoolData> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        _resource: &wl_shm_pool::WlShmPool,
        request: wl_shm_pool::Request,
        data: &ShmPoolData,
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_shm_pool::Request::CreateBuffer {
                id,
                offset,
                width,
                height,
                stride,
                format,
            } => {
                let fmt = match format {
                    WEnum::Value(wl_shm::Format::Argb8888) => ShmPixelFormat::Argb8888,
                    WEnum::Value(wl_shm::Format::Xrgb8888) => ShmPixelFormat::Xrgb8888,
                    WEnum::Value(wl_shm::Format::Abgr8888) => ShmPixelFormat::Abgr8888,
                    WEnum::Value(wl_shm::Format::Xbgr8888) => ShmPixelFormat::Xbgr8888,
                    _ => ShmPixelFormat::Argb8888,
                };
                let buf = data_init.init(id, ());
                state.buffers.insert(
                    buf.id(),
                    BufferBacking::Shm(ShmBufferData {
                        pool: Arc::clone(&data.inner),
                        offset: offset.max(0) as usize,
                        width,
                        height,
                        stride,
                        format: fmt,
                    }),
                );
            }
            wl_shm_pool::Request::Resize { size } => {
                if size > 0 {
                    if let Ok(mut pool) = data.inner.lock() {
                        let _ = pool.resize(size as usize);
                    }
                }
            }
            _ => {}
        }
    }
}

impl Dispatch<wl_buffer::WlBuffer, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &wl_buffer::WlBuffer,
        request: wl_buffer::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        if let wl_buffer::Request::Destroy = request {
            if let Some(BufferBacking::Dmabuf(db)) = state.buffers.remove(&resource.id()) {
                for win in state.windows.values() {
                    if let Some(ref nw) = win.native_window {
                        nw.evict_buffer(db.buffer_key);
                    }
                }
            }
        }
    }
}

impl GlobalDispatch<zwp_linux_dmabuf_v1::ZwpLinuxDmabufV1, ()> for CompositorState {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<zwp_linux_dmabuf_v1::ZwpLinuxDmabufV1>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        let dmabuf = data_init.init(resource, ());
        let formats = [
            DRM_FORMAT_ARGB8888,
            DRM_FORMAT_XRGB8888,
            DRM_FORMAT_ABGR8888,
            DRM_FORMAT_XBGR8888,
        ];
        for fmt in formats {
            dmabuf.format(fmt);
            if dmabuf.version() >= 3 {
                dmabuf.modifier(
                    fmt,
                    (DRM_FORMAT_MOD_LINEAR >> 32) as u32,
                    (DRM_FORMAT_MOD_LINEAR & 0xffff_ffff) as u32,
                );
            }
        }
    }
}

impl Dispatch<zwp_linux_dmabuf_v1::ZwpLinuxDmabufV1, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        _resource: &zwp_linux_dmabuf_v1::ZwpLinuxDmabufV1,
        request: zwp_linux_dmabuf_v1::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        if let zwp_linux_dmabuf_v1::Request::CreateParams { params_id } = request {
            let params = data_init.init(params_id, ());
            state
                .dmabuf_params
                .insert(params.id(), DmabufParamsState::default());
        }
    }
}

impl Dispatch<zwp_linux_buffer_params_v1::ZwpLinuxBufferParamsV1, ()> for CompositorState {
    fn request(
        state: &mut Self,
        client: &Client,
        params: &zwp_linux_buffer_params_v1::ZwpLinuxBufferParamsV1,
        request: zwp_linux_buffer_params_v1::Request,
        _data: &(),
        dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            zwp_linux_buffer_params_v1::Request::Add {
                fd,
                plane_idx,
                offset,
                stride,
                modifier_hi,
                modifier_lo,
            } => {
                if plane_idx == 0 {
                    if let Some(p) = state.dmabuf_params.get_mut(&params.id()) {
                        let modifier = ((modifier_hi as u64) << 32) | (modifier_lo as u64);
                        p.plane0 = Some(DmabufPlane {
                            fd,
                            offset,
                            stride,
                            modifier,
                        });
                    }
                }
            }
            zwp_linux_buffer_params_v1::Request::Create {
                width,
                height,
                format,
                ..
            } => {
                let plane0 = state
                    .dmabuf_params
                    .remove(&params.id())
                    .and_then(|p| p.plane0);
                if let Some(plane0) = plane0 {
                    if width > 0 && height > 0 {
                        if let Ok(buf) = client.create_resource::<wl_buffer::WlBuffer, _, Self>(
                            dhandle,
                            1,
                            (),
                        ) {
                            let bkey = state.next_buffer_key;
                            state.next_buffer_key += 1;
                            let ahb = ahb::lookup_ahb_by_fd(plane0.fd.as_raw_fd());
                            state.buffers.insert(
                                buf.id(),
                                BufferBacking::Dmabuf(DmabufBufferData {
                                    buffer_key: bkey,
                                    plane0,
                                    width,
                                    height,
                                    drm_format: format,
                                    ahb,
                                }),
                            );
                            params.created(&buf);
                            return;
                        }
                    }
                }
                params.failed();
            }
            zwp_linux_buffer_params_v1::Request::CreateImmed {
                buffer_id,
                width,
                height,
                format,
                ..
            } => {
                let plane0 = state
                    .dmabuf_params
                    .remove(&params.id())
                    .and_then(|p| p.plane0);
                let buf = data_init.init(buffer_id, ());
                if let Some(plane0) = plane0 {
                    if width > 0 && height > 0 {
                        let bkey = state.next_buffer_key;
                        state.next_buffer_key += 1;
                        let ahb = ahb::lookup_ahb_by_fd(plane0.fd.as_raw_fd());
                        state.buffers.insert(
                            buf.id(),
                            BufferBacking::Dmabuf(DmabufBufferData {
                                buffer_key: bkey,
                                plane0,
                                width,
                                height,
                                drm_format: format,
                                ahb,
                            }),
                        );
                    }
                }
            }
            zwp_linux_buffer_params_v1::Request::Destroy => {
                state.dmabuf_params.remove(&params.id());
            }
            _ => {}
        }
    }
}

impl GlobalDispatch<wl_output::WlOutput, ()> for CompositorState {
    fn bind(
        state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<wl_output::WlOutput>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        let output = data_init.init(resource, ());
        let phys_w = ((state.screen_width.max(320) as i64 * 254) / 2400).max(50) as i32;
        let phys_h = ((state.screen_height.max(320) as i64 * 254) / 2400).max(50) as i32;
        output.geometry(
            0,
            0,
            phys_w,
            phys_h,
            wl_output::Subpixel::Unknown,
            "Android".to_string(),
            "WaylandBridge".to_string(),
            wl_output::Transform::Normal,
        );
        output.mode(
            wl_output::Mode::Current | wl_output::Mode::Preferred,
            state.screen_width,
            state.screen_height,
            state.refresh_mhz,
        );
        if output.version() >= 2 {
            output.scale(1);
            output.done();
        }
        state.outputs.push(output);
    }
}

impl Dispatch<wl_output::WlOutput, ()> for CompositorState {
    fn request(
        _state: &mut Self,
        _client: &Client,
        _resource: &wl_output::WlOutput,
        _request: wl_output::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
    }
}

impl GlobalDispatch<wl_seat::WlSeat, ()> for CompositorState {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<wl_seat::WlSeat>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        let seat = data_init.init(resource, ());
        seat.capabilities(
            wl_seat::Capability::Keyboard
                | wl_seat::Capability::Pointer
                | wl_seat::Capability::Touch,
        );
        if seat.version() >= 2 {
            seat.name("seat0".to_string());
        }
    }
}

impl Dispatch<wl_seat::WlSeat, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        _resource: &wl_seat::WlSeat,
        request: wl_seat::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_seat::Request::GetKeyboard { id } => {
                let kb = data_init.init(id, ());
                if let Ok((fd, size)) = xkb_keymap::create_keymap_fd() {
                    kb.keymap(wl_keyboard::KeymapFormat::XkbV1, fd.as_fd(), size);
                }
                if kb.version() >= 4 {
                    kb.repeat_info(25, 600);
                }
                if let Some(focused_id) = state.focused_window {
                    if let Some(surf) = state.windows.get(&focused_id).map(|w| w.surface.clone()) {
                        if kb.client() == surf.client() {
                            let serial = state.next_serial();
                            kb.enter(serial, &surf, Vec::new());
                        }
                    }
                }
                state.keyboards.push(kb);
            }
            wl_seat::Request::GetPointer { id } => {
                let ptr = data_init.init(id, ());
                state.pointers.push(ptr);
            }
            wl_seat::Request::GetTouch { id } => {
                let touch = data_init.init(id, ());
                state.touches.push(touch);
            }
            _ => {}
        }
    }
}

impl Dispatch<wl_keyboard::WlKeyboard, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &wl_keyboard::WlKeyboard,
        request: wl_keyboard::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        if let wl_keyboard::Request::Release = request {
            state.keyboards.retain(|k| k.id() != resource.id());
        }
    }
}

impl Dispatch<wl_pointer::WlPointer, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &wl_pointer::WlPointer,
        request: wl_pointer::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_pointer::Request::SetCursor {
                surface,
                hotspot_x,
                hotspot_y,
                ..
            } => {
                state.cursor = surface.map(|s| CursorInfo {
                    surface_id: s.id(),
                    hotspot_x,
                    hotspot_y,
                });
                state.publish_cursor_bitmap();
            }
            wl_pointer::Request::Release => {
                state.pointers.retain(|p| p.id() != resource.id());
            }
            _ => {}
        }
    }
}

impl Dispatch<wl_touch::WlTouch, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &wl_touch::WlTouch,
        request: wl_touch::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        if let wl_touch::Request::Release = request {
            state.touches.retain(|t| t.id() != resource.id());
        }
    }
}

impl GlobalDispatch<wl_data_device_manager::WlDataDeviceManager, ()> for CompositorState {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<wl_data_device_manager::WlDataDeviceManager>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        data_init.init(resource, ());
    }
}

impl Dispatch<wl_data_device_manager::WlDataDeviceManager, ()> for CompositorState {
    fn request(
        state: &mut Self,
        client: &Client,
        _resource: &wl_data_device_manager::WlDataDeviceManager,
        request: wl_data_device_manager::Request,
        _data: &(),
        dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_data_device_manager::Request::CreateDataSource { id } => {
                let src = data_init.init(id, ());
                state.data_source_mimes.insert(src.id(), Vec::new());
            }
            wl_data_device_manager::Request::GetDataDevice { id, .. } => {
                let dev = data_init.init(id, ());
                state.data_devices.push(dev);
                state.offer_clipboard_to_client(dhandle, client);
            }
            _ => {}
        }
    }
}

impl Dispatch<wl_data_device::WlDataDevice, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &wl_data_device::WlDataDevice,
        request: wl_data_device::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_data_device::Request::SetSelection { source, .. } => {
                if let Some(src) = source {
                    let mime = state
                        .data_source_mimes
                        .get(&src.id())
                        .and_then(|mimes| {
                            mimes
                                .iter()
                                .find(|m| m.as_str() == "text/plain;charset=utf-8")
                                .or_else(|| mimes.iter().find(|m| m.as_str() == "UTF8_STRING"))
                                .or_else(|| mimes.iter().find(|m| m.starts_with("text/plain")))
                                .cloned()
                        });
                    if let Some(mime_type) = mime {
                        let mut fds = [-1 as RawFd; 2];
                        if unsafe { libc::pipe2(fds.as_mut_ptr(), libc::O_CLOEXEC) } == 0 {
                            let read_fd = unsafe { OwnedFd::from_raw_fd(fds[0]) };
                            let write_fd = unsafe { OwnedFd::from_raw_fd(fds[1]) };
                            src.send(mime_type, write_fd.as_fd());
                            drop(write_fd);
                            let cb = Arc::clone(&state.callback);
                            let _ = thread::Builder::new()
                                .name("lar-clip-read".to_string())
                                .spawn(move || {
                                    use std::io::Read;
                                    let mut file = std::fs::File::from(read_fd);
                                    let mut buf = Vec::new();
                                    let mut chunk = [0u8; 4096];
                                    while buf.len() < 262_144 {
                                        match file.read(&mut chunk) {
                                            Ok(0) => break,
                                            Ok(n) => buf.extend_from_slice(&chunk[..n]),
                                            Err(_) => break,
                                        }
                                    }
                                    if let Ok(text) = String::from_utf8(buf) {
                                        if !text.is_empty() {
                                            cb.on_clipboard_changed(&text);
                                        }
                                    }
                                });
                        }
                    }
                }
            }
            wl_data_device::Request::Release => {
                state.data_devices.retain(|d| d.id() != resource.id());
            }
            _ => {}
        }
    }
}

impl Dispatch<wl_data_source::WlDataSource, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &wl_data_source::WlDataSource,
        request: wl_data_source::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            wl_data_source::Request::Offer { mime_type } => {
                state
                    .data_source_mimes
                    .entry(resource.id())
                    .or_default()
                    .push(mime_type);
            }
            wl_data_source::Request::Destroy => {
                state.data_source_mimes.remove(&resource.id());
            }
            _ => {}
        }
    }
}

impl Dispatch<wl_data_offer::WlDataOffer, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        _resource: &wl_data_offer::WlDataOffer,
        request: wl_data_offer::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        if let wl_data_offer::Request::Receive { fd, .. } = request {
            if let Some(text) = state.clipboard_text.clone() {
                let _ = thread::Builder::new()
                    .name("lar-clip-write".to_string())
                    .spawn(move || {
                        use std::io::Write;
                        let mut file = std::fs::File::from(fd);
                        let _ = file.write_all(text.as_bytes());
                    });
            }
        }
    }
}

impl GlobalDispatch<xdg_wm_base::XdgWmBase, ()> for CompositorState {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<xdg_wm_base::XdgWmBase>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        data_init.init(resource, ());
    }
}

impl Dispatch<xdg_wm_base::XdgWmBase, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        _resource: &xdg_wm_base::XdgWmBase,
        request: xdg_wm_base::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            xdg_wm_base::Request::CreatePositioner { id } => {
                let pos = data_init.init(id, ());
                state.positioners.insert(pos.id(), PositionerState::default());
            }
            xdg_wm_base::Request::GetXdgSurface { id, surface } => {
                let xdg_surf = data_init.init(id, ());
                state.xdg_surface_to_wl.insert(xdg_surf.id(), surface);
            }
            xdg_wm_base::Request::Pong { .. } => {}
            _ => {}
        }
    }
}

impl Dispatch<xdg_positioner::XdgPositioner, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &xdg_positioner::XdgPositioner,
        request: xdg_positioner::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            xdg_positioner::Request::SetSize { width, height } => {
                if let Some(p) = state.positioners.get_mut(&resource.id()) {
                    p.width = width;
                    p.height = height;
                }
            }
            xdg_positioner::Request::SetAnchorRect {
                x,
                y,
                width,
                height,
            } => {
                if let Some(p) = state.positioners.get_mut(&resource.id()) {
                    p.anchor_x = x;
                    p.anchor_y = y;
                    p.anchor_w = width;
                    p.anchor_h = height;
                }
            }
            xdg_positioner::Request::SetAnchor { anchor } => {
                if let Some(p) = state.positioners.get_mut(&resource.id()) {
                    p.anchor = u32::from(anchor);
                }
            }
            xdg_positioner::Request::SetGravity { gravity } => {
                if let Some(p) = state.positioners.get_mut(&resource.id()) {
                    p.gravity = u32::from(gravity);
                }
            }
            xdg_positioner::Request::SetOffset { x, y } => {
                if let Some(p) = state.positioners.get_mut(&resource.id()) {
                    p.offset_x = x;
                    p.offset_y = y;
                }
            }
            xdg_positioner::Request::Destroy => {
                state.positioners.remove(&resource.id());
            }
            _ => {}
        }
    }
}

impl Dispatch<xdg_surface::XdgSurface, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        xdg_surf: &xdg_surface::XdgSurface,
        request: xdg_surface::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            xdg_surface::Request::GetToplevel { id } => {
                let toplevel = data_init.init(id, ());
                if let Some(wl_surf) = state.xdg_surface_to_wl.get(&xdg_surf.id()).cloned() {
                    let window_id = state.next_window_id;
                    state.next_window_id += 1;

                    if let Some(s) = state.surfaces.get_mut(&wl_surf.id()) {
                        s.window_id = Some(window_id);
                    }
                    state.xdg_surface_to_window.insert(xdg_surf.id(), window_id);
                    state.toplevel_to_window.insert(toplevel.id(), window_id);
                    state.windows.insert(
                        window_id,
                        ToplevelState {
                            surface: wl_surf,
                            xdg_surface: xdg_surf.clone(),
                            xdg_toplevel: toplevel,
                            title: format!("Linux Window #{window_id}"),
                            app_id: String::new(),
                            width: state.screen_width,
                            height: state.screen_height,
                            initial_configure_sent: false,
                            announced_to_android: false,
                            native_window: None,
                            last_buffer: None,
                        },
                    );
                }
            }
            xdg_surface::Request::GetPopup {
                id,
                parent,
                positioner,
            } => {
                let popup = data_init.init(id, ());
                if let Some(wl_surf) = state.xdg_surface_to_wl.get(&xdg_surf.id()).cloned() {
                    let (parent_window_id, parent_off_x, parent_off_y, parent_w, parent_h) =
                        if let Some(ref parent_xdg) = parent {
                            if let Some(&wid) = state.xdg_surface_to_window.get(&parent_xdg.id()) {
                                let (w, h) = state
                                    .windows
                                    .get(&wid)
                                    .map(|win| (win.width, win.height))
                                    .unwrap_or((state.screen_width, state.screen_height));
                                (wid, 0, 0, w, h)
                            } else if let Some(&ppid) =
                                state.xdg_surface_to_popup.get(&parent_xdg.id())
                            {
                                if let Some(pp) = state.popups.get(&ppid) {
                                    let (w, h) = state
                                        .windows
                                        .get(&pp.parent_window_id)
                                        .map(|win| (win.width, win.height))
                                        .unwrap_or((state.screen_width, state.screen_height));
                                    (pp.parent_window_id, pp.x, pp.y, w, h)
                                } else {
                                    (
                                        state.focused_window.unwrap_or(1),
                                        0,
                                        0,
                                        state.screen_width,
                                        state.screen_height,
                                    )
                                }
                            } else {
                                (
                                    state.focused_window.unwrap_or(1),
                                    0,
                                    0,
                                    state.screen_width,
                                    state.screen_height,
                                )
                            }
                        } else {
                            (
                                state.focused_window.unwrap_or(1),
                                0,
                                0,
                                state.screen_width,
                                state.screen_height,
                            )
                        };

                    let pos = state
                        .positioners
                        .get(&positioner.id())
                        .cloned()
                        .unwrap_or_default();
                    let (rx, ry, rw, rh) = pos.compute_rect(parent_w, parent_h);
                    let px = (parent_off_x + rx).clamp(0, (parent_w - rw).max(0));
                    let py = (parent_off_y + ry).clamp(0, (parent_h - rh).max(0));

                    let popup_id = state.next_popup_id;
                    state.next_popup_id += 1;

                    if let Some(s) = state.surfaces.get_mut(&wl_surf.id()) {
                        s.popup_id = Some(popup_id);
                    }
                    state.xdg_surface_to_popup.insert(xdg_surf.id(), popup_id);
                    state.popup_obj_to_id.insert(popup.id(), popup_id);
                    state.popup_order.push(popup_id);
                    state.popups.insert(
                        popup_id,
                        PopupState {
                            parent_window_id,
                            surface: wl_surf,
                            xdg_surface: xdg_surf.clone(),
                            xdg_popup: popup,
                            x: px,
                            y: py,
                            width: rw,
                            height: rh,
                            geom_x: 0,
                            geom_y: 0,
                            configured: false,
                            grabbed: false,
                        },
                    );
                }
            }
            xdg_surface::Request::SetWindowGeometry { x, y, width, height } => {
                if let Some(&pid) = state.xdg_surface_to_popup.get(&xdg_surf.id()) {
                    if let Some(p) = state.popups.get_mut(&pid) {
                        p.geom_x = x;
                        p.geom_y = y;
                        if width > 0 && height > 0 {
                            p.width = width;
                            p.height = height;
                        }
                    }
                }
            }
            xdg_surface::Request::Destroy => {
                state.xdg_surface_to_wl.remove(&xdg_surf.id());
                state.xdg_surface_to_window.remove(&xdg_surf.id());
                if let Some(pid) = state.xdg_surface_to_popup.remove(&xdg_surf.id()) {
                    let parent_win = state.popups.get(&pid).map(|p| p.parent_window_id);
                    state.remove_popup(pid);
                    if let Some(pwin) = parent_win {
                        state.present_window_latest(pwin);
                    }
                }
            }
            _ => {}
        }
    }
}

impl Dispatch<xdg_popup::XdgPopup, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        resource: &xdg_popup::XdgPopup,
        request: xdg_popup::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        match request {
            xdg_popup::Request::Grab { .. } => {
                if let Some(&pid) = state.popup_obj_to_id.get(&resource.id()) {
                    if let Some(p) = state.popups.get_mut(&pid) {
                        p.grabbed = true;
                    }
                }
            }
            xdg_popup::Request::Reposition { positioner, token } => {
                if let Some(&pid) = state.popup_obj_to_id.get(&resource.id()) {
                    let pos = state
                        .positioners
                        .get(&positioner.id())
                        .cloned()
                        .unwrap_or_default();
                    let cfg_args = if let Some(p) = state.popups.get_mut(&pid) {
                        let (pw, ph) = state
                            .windows
                            .get(&p.parent_window_id)
                            .map(|w| (w.width, w.height))
                            .unwrap_or((state.screen_width, state.screen_height));
                        let (x, y, w, h) = pos.compute_rect(pw, ph);
                        p.x = x;
                        p.y = y;
                        p.width = w;
                        p.height = h;
                        Some((p.xdg_popup.clone(), p.xdg_surface.clone(), x, y, w, h))
                    } else {
                        None
                    };
                    if let Some((xp, xs, x, y, w, h)) = cfg_args {
                        let serial = state.next_serial();
                        if xp.version() >= 3 {
                            xp.repositioned(token);
                        }
                        xp.configure(x, y, w, h);
                        xs.configure(serial);
                    }
                }
            }
            xdg_popup::Request::Destroy => {
                if let Some(pid) = state.popup_obj_to_id.remove(&resource.id()) {
                    let parent_win = state.popups.get(&pid).map(|p| p.parent_window_id);
                    state.remove_popup(pid);
                    if let Some(pwin) = parent_win {
                        state.present_window_latest(pwin);
                    }
                }
            }
            _ => {}
        }
    }
}

impl Dispatch<xdg_toplevel::XdgToplevel, ()> for CompositorState {
    fn request(
        state: &mut Self,
        _client: &Client,
        toplevel: &xdg_toplevel::XdgToplevel,
        request: xdg_toplevel::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
        let Some(&window_id) = state.toplevel_to_window.get(&toplevel.id()) else {
            return;
        };
        match request {
            xdg_toplevel::Request::SetTitle { title } => {
                if let Some(win) = state.windows.get_mut(&window_id) {
                    win.title = title.clone();
                    if win.announced_to_android {
                        state.callback.on_toplevel_title_changed(window_id, &title);
                    }
                }
            }
            xdg_toplevel::Request::SetAppId { app_id } => {
                if let Some(win) = state.windows.get_mut(&window_id) {
                    win.app_id = app_id;
                }
            }
            xdg_toplevel::Request::SetMaximized | xdg_toplevel::Request::UnsetMaximized => {
                state.send_configure(window_id);
            }
            xdg_toplevel::Request::SetMinimized => {
                state.callback.on_toplevel_minimized(window_id);
            }
            xdg_toplevel::Request::Destroy => {
                state.toplevel_to_window.remove(&toplevel.id());
                if state.windows.remove(&window_id).is_some() {
                    if state.focused_window == Some(window_id) {
                        state.focused_window = None;
                    }
                    if state.pointer_window == Some(window_id) {
                        state.pointer_window = None;
                    }
                    state.callback.on_toplevel_closed(window_id);
                }
            }
            _ => {}
        }
    }
}

impl GlobalDispatch<wp_viewporter::WpViewporter, ()> for CompositorState {
    fn bind(
        _state: &mut Self,
        _handle: &DisplayHandle,
        _client: &Client,
        resource: New<wp_viewporter::WpViewporter>,
        _global_data: &(),
        data_init: &mut DataInit<'_, Self>,
    ) {
        data_init.init(resource, ());
    }
}

impl Dispatch<wp_viewporter::WpViewporter, ()> for CompositorState {
    fn request(
        _state: &mut Self,
        _client: &Client,
        _resource: &wp_viewporter::WpViewporter,
        request: wp_viewporter::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        data_init: &mut DataInit<'_, Self>,
    ) {
        if let wp_viewporter::Request::GetViewport { id, surface: _ } = request {
            data_init.init(id, ());
        }
    }
}

impl Dispatch<wp_viewport::WpViewport, ()> for CompositorState {
    fn request(
        _state: &mut Self,
        _client: &Client,
        _resource: &wp_viewport::WpViewport,
        _request: wp_viewport::Request,
        _data: &(),
        _dhandle: &DisplayHandle,
        _data_init: &mut DataInit<'_, Self>,
    ) {
    }
}
