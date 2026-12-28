use std::ffi::c_void;
use std::path::PathBuf;
use std::sync::{Arc, Mutex, OnceLock};

use jni::objects::{GlobalRef, JClass, JObject, JString, JValue};
use jni::sys::{jboolean, jfloat, jint, jlong, JNI_FALSE, JNI_TRUE};
use jni::{JNIEnv, JavaVM};

use crate::android_window::NativeWindow;
use crate::audio_bridge::AudioServerHandle;
use crate::compositor::{CompositorHandle, UiCommand, WindowEventCallback};
use crate::vpu_bridge::VpuServerHandle;

static COMPOSITOR: OnceLock<Mutex<Option<CompositorHandle>>> = OnceLock::new();
static AUDIO_SERVER: OnceLock<Mutex<Option<AudioServerHandle>>> = OnceLock::new();
static VPU_SERVER: OnceLock<Mutex<Option<VpuServerHandle>>> = OnceLock::new();

fn compositor_slot() -> &'static Mutex<Option<CompositorHandle>> {
    COMPOSITOR.get_or_init(|| Mutex::new(None))
}

fn audio_slot() -> &'static Mutex<Option<AudioServerHandle>> {
    AUDIO_SERVER.get_or_init(|| Mutex::new(None))
}

fn vpu_slot() -> &'static Mutex<Option<VpuServerHandle>> {
    VPU_SERVER.get_or_init(|| Mutex::new(None))
}

struct JniWindowCallback {
    vm: JavaVM,
    listener: GlobalRef,
}

impl WindowEventCallback for JniWindowCallback {
    fn on_toplevel_created(&self, window_id: u64, title: &str, app_id: &str) {
        if let Ok(mut env) = self.vm.attach_current_thread() {
            if let (Ok(jtitle), Ok(japp_id)) = (env.new_string(title), env.new_string(app_id)) {
                let _ = env.call_method(
                    self.listener.as_obj(),
                    "onToplevelCreated",
                    "(JLjava/lang/String;Ljava/lang/String;)V",
                    &[
                        JValue::Long(window_id as jlong),
                        JValue::Object(&jtitle),
                        JValue::Object(&japp_id),
                    ],
                );
            }
        }
    }

    fn on_toplevel_title_changed(&self, window_id: u64, title: &str) {
        if let Ok(mut env) = self.vm.attach_current_thread() {
            if let Ok(jtitle) = env.new_string(title) {
                let _ = env.call_method(
                    self.listener.as_obj(),
                    "onToplevelTitleChanged",
                    "(JLjava/lang/String;)V",
                    &[JValue::Long(window_id as jlong), JValue::Object(&jtitle)],
                );
            }
        }
    }

    fn on_toplevel_minimized(&self, window_id: u64) {
        if let Ok(mut env) = self.vm.attach_current_thread() {
            let _ = env.call_method(
                self.listener.as_obj(),
                "onToplevelMinimized",
                "(J)V",
                &[JValue::Long(window_id as jlong)],
            );
        }
    }

    fn on_toplevel_closed(&self, window_id: u64) {
        if let Ok(mut env) = self.vm.attach_current_thread() {
            let _ = env.call_method(
                self.listener.as_obj(),
                "onToplevelClosed",
                "(J)V",
                &[JValue::Long(window_id as jlong)],
            );
        }
    }

    fn on_clipboard_changed(&self, text: &str) {
        if let Ok(mut env) = self.vm.attach_current_thread() {
            if let Ok(jtext) = env.new_string(text) {
                let _ = env.call_method(
                    self.listener.as_obj(),
                    "onClipboardChanged",
                    "(Ljava/lang/String;)V",
                    &[JValue::Object(&jtext)],
                );
            }
        }
    }

    fn on_cursor_changed(
        &self,
        window_id: u64,
        width: i32,
        height: i32,
        hotspot_x: i32,
        hotspot_y: i32,
        rgba_pixels: &[u8],
    ) {
        if let Ok(mut env) = self.vm.attach_current_thread() {
            if let Ok(jbytes) = env.byte_array_from_slice(rgba_pixels) {
                let _ = env.call_method(
                    self.listener.as_obj(),
                    "onCursorChanged",
                    "(JIIII[B)V",
                    &[
                        JValue::Long(window_id as jlong),
                        JValue::Int(width as jint),
                        JValue::Int(height as jint),
                        JValue::Int(hotspot_x as jint),
                        JValue::Int(hotspot_y as jint),
                        JValue::Object(&jbytes),
                    ],
                );
            }
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeStartServer(
    mut env: JNIEnv,
    _class: JClass,
    socket_path: JString,
    screen_width: jint,
    screen_height: jint,
    refresh_mhz: jint,
    listener: JObject,
) -> jboolean {
    let path_str: String = match env.get_string(&socket_path) {
        Ok(s) => s.into(),
        Err(_) => return JNI_FALSE,
    };
    let vm = match env.get_java_vm() {
        Ok(v) => v,
        Err(_) => return JNI_FALSE,
    };
    let listener_ref = match env.new_global_ref(listener) {
        Ok(r) => r,
        Err(_) => return JNI_FALSE,
    };

    let cb = Arc::new(JniWindowCallback {
        vm,
        listener: listener_ref,
    });

    let mut guard = match compositor_slot().lock() {
        Ok(g) => g,
        Err(_) => return JNI_FALSE,
    };
    if let Some(mut existing) = guard.take() {
        existing.shutdown();
    }

    let wayland_path = PathBuf::from(path_str);
    let audio_path = wayland_path
        .parent()
        .map(|p| p.join("audio-pcm"))
        .unwrap_or_else(|| PathBuf::from("/tmp/lar-audio-pcm"));
    let vpu_path = wayland_path
        .parent()
        .map(|p| p.join("vpu-codec"))
        .unwrap_or_else(|| PathBuf::from("/tmp/lar-vpu-codec"));

    match CompositorHandle::start(wayland_path, screen_width, screen_height, refresh_mhz, cb) {
        Ok(handle) => {
            *guard = Some(handle);
            if let Ok(mut ag) = audio_slot().lock() {
                if let Some(mut old_audio) = ag.take() {
                    old_audio.shutdown();
                }
                if let Ok(ah) = AudioServerHandle::start(audio_path) {
                    *ag = Some(ah);
                }
            }
            if let Ok(mut vg) = vpu_slot().lock() {
                if let Some(mut old_vpu) = vg.take() {
                    old_vpu.shutdown();
                }
                if let Ok(vh) = VpuServerHandle::start(vpu_path) {
                    *vg = Some(vh);
                }
            }
            JNI_TRUE
        }
        Err(_) => JNI_FALSE,
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeOnVsync(
    _env: JNIEnv,
    _class: JClass,
) {
    if !crate::compositor::has_pending_frame_callbacks() {
        return;
    }
    if let Ok(guard) = compositor_slot().try_lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::VsyncTick);
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeStopServer(
    _env: JNIEnv,
    _class: JClass,
) {
    if let Ok(mut guard) = compositor_slot().lock() {
        if let Some(mut handle) = guard.take() {
            handle.shutdown();
        }
    }
    if let Ok(mut ag) = audio_slot().lock() {
        if let Some(mut audio) = ag.take() {
            audio.shutdown();
        }
    }
    if let Ok(mut vg) = vpu_slot().lock() {
        if let Some(mut vpu) = vg.take() {
            vpu.shutdown();
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeAttachSurface(
    env: JNIEnv,
    _class: JClass,
    window_id: jlong,
    surface: JObject,
    width: jint,
    height: jint,
) {
    let native_win = unsafe {
        NativeWindow::from_surface(env.get_raw() as *mut c_void, surface.as_raw() as *mut c_void)
    };
    let Some(window) = native_win else {
        return;
    };
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::AttachSurface {
                window_id: window_id as u64,
                window,
                width,
                height,
            });
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeDetachSurface(
    _env: JNIEnv,
    _class: JClass,
    window_id: jlong,
) {
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::DetachSurface {
                window_id: window_id as u64,
            });
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeResizeWindow(
    _env: JNIEnv,
    _class: JClass,
    window_id: jlong,
    width: jint,
    height: jint,
) {
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::ResizeWindow {
                window_id: window_id as u64,
                width,
                height,
            });
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeCloseWindow(
    _env: JNIEnv,
    _class: JClass,
    window_id: jlong,
) {
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::CloseWindow {
                window_id: window_id as u64,
            });
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeSetFocus(
    _env: JNIEnv,
    _class: JClass,
    window_id: jlong,
    focused: jboolean,
) {
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::SetFocus {
                window_id: window_id as u64,
                focused: focused != JNI_FALSE,
            });
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeSendTouch(
    _env: JNIEnv,
    _class: JClass,
    window_id: jlong,
    action: jint,
    pointer_id: jint,
    x: jfloat,
    y: jfloat,
) {
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::Touch {
                window_id: window_id as u64,
                action,
                pointer_id,
                x: x as f64,
                y: y as f64,
            });
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeSendPointer(
    _env: JNIEnv,
    _class: JClass,
    window_id: jlong,
    action: jint,
    x: jfloat,
    y: jfloat,
    button: jint,
    scroll_dx: jfloat,
    scroll_dy: jfloat,
) {
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::Pointer {
                window_id: window_id as u64,
                action,
                x: x as f64,
                y: y as f64,
                button: button as u32,
                scroll_dx: scroll_dx as f64,
                scroll_dy: scroll_dy as f64,
            });
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeSendKey(
    _env: JNIEnv,
    _class: JClass,
    window_id: jlong,
    evdev_keycode: jint,
    pressed: jboolean,
    mods_depressed: jint,
) {
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::Key {
                window_id: window_id as u64,
                evdev_keycode: evdev_keycode as u32,
                pressed: pressed != JNI_FALSE,
                mods_depressed: mods_depressed as u32,
            });
        }
    }
}

#[no_mangle]
pub extern "system" fn Java_com_lar_runner_wayland_WaylandBridge_nativeSetClipboard(
    mut env: JNIEnv,
    _class: JClass,
    text: JString,
) {
    let text_str: String = match env.get_string(&text) {
        Ok(s) => s.into(),
        Err(_) => return,
    };
    if let Ok(guard) = compositor_slot().lock() {
        if let Some(ref handle) = *guard {
            handle.send(UiCommand::SetClipboard { text: text_str });
        }
    }
}
