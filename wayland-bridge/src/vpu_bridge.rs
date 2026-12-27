//! Universal Android NDK `AMediaCodec` hardware VPU bridge server.
//!
//! Exposes a framed binary Unix domain socket (`/run/lar/vpu-codec`) to Linux guest
//! VA-API drivers (`lar_drv_video.so`), bridging standard Linux hardware video decode
//! requests (H.264/AVC, HEVC/H.265, VP9, AV1) onto Android's native Codec2 VPU
//! (`c2.qti.*`, `c2.exynos.*`, `c2.mtk.*`, etc.) with zero-copy shared `memfd` NV12
//! output slots.

#[cfg(not(target_os = "android"))]
use std::collections::VecDeque;
use std::ffi::CString;
use std::io::{self, Read, Write};
use std::os::fd::{AsRawFd, RawFd};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
#[cfg(target_os = "android")]
use std::sync::OnceLock;
use std::thread::{self, JoinHandle};
use std::time::Duration;

const PROTOCOL_MAGIC: u32 = 0x5650_5531; // "1UPV" (LE)

const CMD_QUERY_CAPS: u16 = 1;
const CMD_OPEN_SESSION: u16 = 2;
const CMD_DECODE_FRAME: u16 = 3;
const CMD_POLL_OUTPUT: u16 = 4;
const CMD_FLUSH: u16 = 5;
const CMD_CLOSE_SESSION: u16 = 6;

pub const CODEC_H264: u32 = 1 << 0;
pub const CODEC_HEVC: u32 = 1 << 1;
pub const CODEC_VP9: u32 = 1 << 2;
pub const CODEC_AV1: u32 = 1 << 3;

const STATUS_OK: i32 = 0;
const STATUS_NEED_MORE_DATA: i32 = 1;
const STATUS_ERR_BAD_REQ: i32 = -1;
const STATUS_ERR_NO_SESSION: i32 = -2;
const STATUS_ERR_CODEC: i32 = -3;

const DECODE_FLAG_EOS: u16 = 1 << 0;
#[cfg(target_os = "android")]
const DECODE_FLAG_KEYFRAME: u16 = 1 << 1;
const DECODE_FLAG_NO_OUTPUT: u16 = 1 << 2;

const MAX_SLOTS: usize = 32;
const MAX_REQUEST_PAYLOAD: usize = 16 * 1024 * 1024;

#[derive(Debug, Clone, Copy)]
struct DecodedFrameMeta {
    pts_us: u64,
    width: u32,
    height: u32,
    y_stride: u32,
    uv_stride: u32,
    y_offset: u32,
    uv_offset: u32,
    slot_idx: u32,
}

#[cfg(target_os = "android")]
mod android_log {
    use std::ffi::{c_char, CString};
    #[link(name = "log")]
    extern "C" {
        fn __android_log_write(prio: i32, tag: *const c_char, text: *const c_char) -> i32;
    }
    pub fn info(msg: &str) {
        if let (Ok(tag), Ok(text)) = (CString::new("LarVpuBridge"), CString::new(msg)) {
            unsafe {
                __android_log_write(4, tag.as_ptr(), text.as_ptr());
            }
        }
    }
    pub fn warn(msg: &str) {
        if let (Ok(tag), Ok(text)) = (CString::new("LarVpuBridge"), CString::new(msg)) {
            unsafe {
                __android_log_write(5, tag.as_ptr(), text.as_ptr());
            }
        }
    }
}

#[cfg(not(target_os = "android"))]
mod android_log {
    pub fn info(_msg: &str) {}
    pub fn warn(_msg: &str) {}
}

/// Shared anonymous `memfd` region divided into `MAX_SLOTS` NV12 frame slots.
/// Written directly by the Android VPU server and `mmap`'d read-only/read-write by the guest
/// VA-API driver so decoded YUV frames never traverse the Unix socket.
struct SharedFramePool {
    fd: RawFd,
    ptr: *mut u8,
    total_size: usize,
    slot_size: usize,
    next_slot: usize,
}

unsafe impl Send for SharedFramePool {}

impl SharedFramePool {
    fn new(width: u32, height: u32) -> io::Result<Self> {
        let aligned_w = ((width.max(64) + 63) & !63) as usize;
        let aligned_h = ((height.max(64) + 63) & !63) as usize;
        // Allocate enough per-slot space for NV12 + 4K alignment headroom.
        let raw_slot = aligned_w * aligned_h * 3 / 2 + 4096;
        let slot_size = (raw_slot + 4095) & !4095;
        let total_size = slot_size * MAX_SLOTS;

        let name = CString::new("lar-vpu-nv12").unwrap();
        let fd = unsafe {
            libc::syscall(libc::SYS_memfd_create, name.as_ptr(), libc::MFD_CLOEXEC) as RawFd
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        if unsafe { libc::ftruncate(fd, total_size as libc::off_t) } != 0 {
            let err = io::Error::last_os_error();
            unsafe {
                libc::close(fd);
            }
            return Err(err);
        }
        let ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                total_size,
                libc::PROT_READ | libc::PROT_WRITE,
                libc::MAP_SHARED,
                fd,
                0,
            )
        };
        if ptr == libc::MAP_FAILED {
            let err = io::Error::last_os_error();
            unsafe {
                libc::close(fd);
            }
            return Err(err);
        }

        Ok(Self {
            fd,
            ptr: ptr as *mut u8,
            total_size,
            slot_size,
            next_slot: 0,
        })
    }

    fn alloc_slot(&mut self) -> (usize, &mut [u8]) {
        let idx = self.next_slot % MAX_SLOTS;
        self.next_slot = self.next_slot.wrapping_add(1);
        let offset = idx * self.slot_size;
        let slice = unsafe { std::slice::from_raw_parts_mut(self.ptr.add(offset), self.slot_size) };
        (idx, slice)
    }
}

impl Drop for SharedFramePool {
    fn drop(&mut self) {
        unsafe {
            libc::munmap(self.ptr as *mut libc::c_void, self.total_size);
            libc::close(self.fd);
        }
    }
}

#[cfg(target_os = "android")]
mod backend {
    use super::*;
    use std::ffi::{c_char, c_void};

    #[repr(C)]
    struct AMediaCodec {
        _private: [u8; 0],
    }

    #[repr(C)]
    struct AMediaFormat {
        _private: [u8; 0],
    }

    #[repr(C)]
    #[derive(Default, Clone, Copy)]
    struct AMediaCodecBufferInfo {
        offset: i32,
        size: i32,
        presentation_time_us: i64,
        flags: u32,
    }

    const AMEDIA_OK: i32 = 0;
    const AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED: isize = -3;
    const AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED: isize = -2;
    const AMEDIACODEC_INFO_TRY_AGAIN_LATER: isize = -1;

    const AMEDIACODEC_BUFFER_FLAG_KEY_FRAME: u32 = 1;
    const AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM: u32 = 4;

    const COLOR_FORMAT_YUV420_PLANAR: i32 = 19;
    const COLOR_FORMAT_YUV420_SEMI_PLANAR: i32 = 21;
    const COLOR_FORMAT_YUV420_FLEXIBLE: i32 = 0x7F42_0888;

    #[link(name = "mediandk")]
    extern "C" {
        fn AMediaCodec_createDecoderByType(mime_type: *const c_char) -> *mut AMediaCodec;
        fn AMediaCodec_delete(codec: *mut AMediaCodec) -> i32;
        fn AMediaCodec_configure(
            codec: *mut AMediaCodec,
            format: *const AMediaFormat,
            surface: *mut c_void,
            crypto: *mut c_void,
            flags: u32,
        ) -> i32;
        fn AMediaCodec_start(codec: *mut AMediaCodec) -> i32;
        fn AMediaCodec_stop(codec: *mut AMediaCodec) -> i32;
        fn AMediaCodec_flush(codec: *mut AMediaCodec) -> i32;
        fn AMediaCodec_dequeueInputBuffer(codec: *mut AMediaCodec, timeout_us: i64) -> isize;
        fn AMediaCodec_getInputBuffer(
            codec: *mut AMediaCodec,
            idx: usize,
            out_size: *mut usize,
        ) -> *mut u8;
        fn AMediaCodec_queueInputBuffer(
            codec: *mut AMediaCodec,
            idx: usize,
            offset: libc::off_t,
            size: usize,
            time: u64,
            flags: u32,
        ) -> i32;
        fn AMediaCodec_dequeueOutputBuffer(
            codec: *mut AMediaCodec,
            info: *mut AMediaCodecBufferInfo,
            timeout_us: i64,
        ) -> isize;
        fn AMediaCodec_getOutputBuffer(
            codec: *mut AMediaCodec,
            idx: usize,
            out_size: *mut usize,
        ) -> *mut u8;
        fn AMediaCodec_getOutputFormat(codec: *mut AMediaCodec) -> *mut AMediaFormat;
        fn AMediaCodec_releaseOutputBuffer(
            codec: *mut AMediaCodec,
            idx: usize,
            render: bool,
        ) -> i32;

        fn AMediaFormat_new() -> *mut AMediaFormat;
        fn AMediaFormat_delete(format: *mut AMediaFormat) -> i32;
        fn AMediaFormat_setString(
            format: *mut AMediaFormat,
            name: *const c_char,
            value: *const c_char,
        );
        fn AMediaFormat_setInt32(format: *mut AMediaFormat, name: *const c_char, value: i32);
        fn AMediaFormat_getInt32(
            format: *mut AMediaFormat,
            name: *const c_char,
            out: *mut i32,
        ) -> bool;
        fn AMediaFormat_setBuffer(
            format: *mut AMediaFormat,
            name: *const c_char,
            data: *const c_void,
            size: usize,
        );
    }

    fn mime_for_codec(codec_id: u32) -> Option<&'static str> {
        match codec_id {
            CODEC_H264 => Some("video/avc"),
            CODEC_HEVC => Some("video/hevc"),
            CODEC_VP9 => Some("video/x-vnd.on2.vp9"),
            CODEC_AV1 => Some("video/av01"),
            _ => None,
        }
    }

    pub fn probe_supported_codecs() -> u32 {
        static CACHED: OnceLock<u32> = OnceLock::new();
        *CACHED.get_or_init(|| {
            let mut mask = 0u32;
            for (bit, mime) in [
                (CODEC_H264, "video/avc"),
                (CODEC_HEVC, "video/hevc"),
                (CODEC_VP9, "video/x-vnd.on2.vp9"),
                (CODEC_AV1, "video/av01"),
            ] {
                if let Ok(c_mime) = CString::new(mime) {
                    let codec = unsafe { AMediaCodec_createDecoderByType(c_mime.as_ptr()) };
                    if !codec.is_null() {
                        mask |= bit;
                        unsafe {
                            AMediaCodec_delete(codec);
                        }
                    }
                }
            }
            android_log::info(&format!("Probed Android MediaCodec hardware decoders: mask=0x{mask:x}"));
            mask
        })
    }

    #[derive(Clone, Copy)]
    struct OutputGeometry {
        width: usize,
        height: usize,
        stride: usize,
        slice_height: usize,
        crop_left: usize,
        crop_top: usize,
        crop_w: usize,
        crop_h: usize,
        color_format: i32,
    }

    pub struct DecoderSession {
        codec: *mut AMediaCodec,
        geom: OutputGeometry,
        format_queried: bool,
        frames_decoded: u64,
        eos_sent: bool,
    }

    impl DecoderSession {
        pub fn open(
            codec_id: u32,
            width: u32,
            height: u32,
            csd0: &[u8],
            csd1: &[u8],
        ) -> io::Result<Self> {
            let mime = mime_for_codec(codec_id).ok_or_else(|| {
                io::Error::new(io::ErrorKind::InvalidInput, "unsupported codec_id")
            })?;
            let c_mime = CString::new(mime).unwrap();
            let codec = unsafe { AMediaCodec_createDecoderByType(c_mime.as_ptr()) };
            if codec.is_null() {
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    format!("AMediaCodec_createDecoderByType({mime}) returned null"),
                ));
            }

            let fmt = unsafe { AMediaFormat_new() };
            if fmt.is_null() {
                unsafe {
                    AMediaCodec_delete(codec);
                }
                return Err(io::Error::new(io::ErrorKind::Other, "AMediaFormat_new failed"));
            }

            let k_mime = CString::new("mime").unwrap();
            let k_w = CString::new("width").unwrap();
            let k_h = CString::new("height").unwrap();
            let k_cf = CString::new("color-format").unwrap();
            let k_ll = CString::new("low-latency").unwrap();
            let k_prio = CString::new("priority").unwrap();
            let k_csd0 = CString::new("csd-0").unwrap();
            let k_csd1 = CString::new("csd-1").unwrap();

            unsafe {
                AMediaFormat_setString(fmt, k_mime.as_ptr(), c_mime.as_ptr());
                AMediaFormat_setInt32(fmt, k_w.as_ptr(), width as i32);
                AMediaFormat_setInt32(fmt, k_h.as_ptr(), height as i32);
                AMediaFormat_setInt32(fmt, k_cf.as_ptr(), COLOR_FORMAT_YUV420_FLEXIBLE);
                AMediaFormat_setInt32(fmt, k_ll.as_ptr(), 1);
                AMediaFormat_setInt32(fmt, k_prio.as_ptr(), 0);
                if !csd0.is_empty() {
                    AMediaFormat_setBuffer(
                        fmt,
                        k_csd0.as_ptr(),
                        csd0.as_ptr() as *const c_void,
                        csd0.len(),
                    );
                }
                if !csd1.is_empty() {
                    AMediaFormat_setBuffer(
                        fmt,
                        k_csd1.as_ptr(),
                        csd1.as_ptr() as *const c_void,
                        csd1.len(),
                    );
                }
            }

            let cfg_rc = unsafe {
                AMediaCodec_configure(codec, fmt, std::ptr::null_mut(), std::ptr::null_mut(), 0)
            };
            unsafe {
                AMediaFormat_delete(fmt);
            }
            if cfg_rc != AMEDIA_OK {
                unsafe {
                    AMediaCodec_delete(codec);
                }
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    format!("AMediaCodec_configure({mime} {width}x{height}) failed: {cfg_rc}"),
                ));
            }

            let start_rc = unsafe { AMediaCodec_start(codec) };
            if start_rc != AMEDIA_OK {
                unsafe {
                    AMediaCodec_delete(codec);
                }
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    format!("AMediaCodec_start failed: {start_rc}"),
                ));
            }

            let w = width.max(16) as usize;
            let h = height.max(16) as usize;
            android_log::info(&format!(
                "Opened VPU decoder session: mime={mime} {w}x{h} csd0={}B csd1={}B",
                csd0.len(),
                csd1.len()
            ));

            Ok(Self {
                codec,
                geom: OutputGeometry {
                    width: w,
                    height: h,
                    stride: w,
                    slice_height: h,
                    crop_left: 0,
                    crop_top: 0,
                    crop_w: w,
                    crop_h: h,
                    color_format: COLOR_FORMAT_YUV420_SEMI_PLANAR,
                },
                format_queried: false,
                frames_decoded: 0,
                eos_sent: false,
            })
        }

        fn refresh_output_format(&mut self) {
            let fmt = unsafe { AMediaCodec_getOutputFormat(self.codec) };
            if fmt.is_null() {
                return;
            }
            let get_i32 = |key: &str| -> Option<i32> {
                let ck = CString::new(key).ok()?;
                let mut val: i32 = 0;
                if unsafe { AMediaFormat_getInt32(fmt, ck.as_ptr(), &mut val) } {
                    Some(val)
                } else {
                    None
                }
            };

            let w = get_i32("width").unwrap_or(self.geom.width as i32).max(1) as usize;
            let h = get_i32("height").unwrap_or(self.geom.height as i32).max(1) as usize;
            let stride = get_i32("stride").unwrap_or(w as i32).max(w as i32) as usize;
            let slice_h = get_i32("slice-height").unwrap_or(h as i32).max(h as i32) as usize;
            let cf = get_i32("color-format").unwrap_or(self.geom.color_format);

            let cl = get_i32("crop-left").unwrap_or(0).max(0) as usize;
            let ct = get_i32("crop-top").unwrap_or(0).max(0) as usize;
            let cr = get_i32("crop-right")
                .map(|v| (v + 1).max(1) as usize)
                .unwrap_or(w)
                .min(w);
            let cb = get_i32("crop-bottom")
                .map(|v| (v + 1).max(1) as usize)
                .unwrap_or(h)
                .min(h);

            self.geom = OutputGeometry {
                width: w,
                height: h,
                stride,
                slice_height: slice_h,
                crop_left: cl,
                crop_top: ct,
                crop_w: cr.saturating_sub(cl).max(2),
                crop_h: cb.saturating_sub(ct).max(2),
                color_format: cf,
            };
            self.format_queried = true;

            unsafe {
                AMediaFormat_delete(fmt);
            }

            android_log::info(&format!(
                "VPU output format: {}x{} (crop {}x{} @ {},{}) stride={} slice_h={} cf=0x{:x}",
                self.geom.width,
                self.geom.height,
                self.geom.crop_w,
                self.geom.crop_h,
                self.geom.crop_left,
                self.geom.crop_top,
                self.geom.stride,
                self.geom.slice_height,
                self.geom.color_format
            ));
        }

        pub fn queue_input(&mut self, pts_us: u64, flags: u16, data: &[u8]) -> io::Result<()> {
            if self.eos_sent {
                let _ = self.flush();
            }
            let mut in_idx: isize = -1;
            for _ in 0..40 {
                in_idx = unsafe { AMediaCodec_dequeueInputBuffer(self.codec, 5_000) };
                if in_idx >= 0 {
                    break;
                }
            }
            if in_idx < 0 {
                return Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "AMediaCodec_dequeueInputBuffer timed out",
                ));
            }

            let mut cap: usize = 0;
            let ptr = unsafe { AMediaCodec_getInputBuffer(self.codec, in_idx as usize, &mut cap) };
            if ptr.is_null() {
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    "AMediaCodec_getInputBuffer returned null",
                ));
            }
            let copy_len = data.len().min(cap);
            if copy_len > 0 {
                unsafe {
                    std::ptr::copy_nonoverlapping(data.as_ptr(), ptr, copy_len);
                }
            }

            let mut mc_flags: u32 = 0;
            if (flags & DECODE_FLAG_KEYFRAME) != 0 {
                mc_flags |= AMEDIACODEC_BUFFER_FLAG_KEY_FRAME;
            }
            if (flags & DECODE_FLAG_EOS) != 0 {
                mc_flags |= AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM;
                self.eos_sent = true;
            }

            let rc = unsafe {
                AMediaCodec_queueInputBuffer(
                    self.codec,
                    in_idx as usize,
                    0,
                    copy_len,
                    pts_us,
                    mc_flags,
                )
            };
            if rc != AMEDIA_OK {
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    format!("AMediaCodec_queueInputBuffer failed: {rc}"),
                ));
            }
            Ok(())
        }

        pub fn dequeue_output(
            &mut self,
            pool: &mut SharedFramePool,
            timeout_us: i64,
        ) -> io::Result<Option<DecodedFrameMeta>> {
            let mut info = AMediaCodecBufferInfo::default();
            for attempt in 0..8 {
                let wait = if attempt == 0 { timeout_us } else { 2_000 };
                let out_idx = unsafe { AMediaCodec_dequeueOutputBuffer(self.codec, &mut info, wait) };
                if out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED {
                    self.refresh_output_format();
                    continue;
                }
                if out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED {
                    continue;
                }
                if out_idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER {
                    return Ok(None);
                }
                if out_idx < 0 {
                    return Err(io::Error::new(
                        io::ErrorKind::Other,
                        format!("AMediaCodec_dequeueOutputBuffer error: {out_idx}"),
                    ));
                }

                if !self.format_queried {
                    self.refresh_output_format();
                }

                let mut buf_size: usize = 0;
                let ptr =
                    unsafe { AMediaCodec_getOutputBuffer(self.codec, out_idx as usize, &mut buf_size) };
                let meta = if !ptr.is_null() && info.size > 0 {
                    let off = info.offset.max(0) as usize;
                    let avail = buf_size.saturating_sub(off).min(info.size as usize);
                    let src = unsafe { std::slice::from_raw_parts(ptr.add(off), avail) };
                    let (slot_idx, dst) = pool.alloc_slot();
                    let m = self.pack_to_nv12(src, dst, slot_idx, info.presentation_time_us.max(0) as u64);
                    self.frames_decoded += 1;
                    if self.frames_decoded <= 5 || self.frames_decoded % 30 == 0 {
                        android_log::info(&format!(
                            "VPU decoded frame #{}: {}x{} pts={} slot={} raw={}B",
                            self.frames_decoded, m.width, m.height, m.pts_us, m.slot_idx, avail
                        ));
                    }
                    Some(m)
                } else {
                    None
                };

                unsafe {
                    AMediaCodec_releaseOutputBuffer(self.codec, out_idx as usize, false);
                }

                if meta.is_some() {
                    return Ok(meta);
                }
                if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0 {
                    return Ok(None);
                }
            }
            Ok(None)
        }

        fn pack_to_nv12(
            &self,
            src: &[u8],
            dst: &mut [u8],
            slot_idx: usize,
            pts_us: u64,
        ) -> DecodedFrameMeta {
            let g = self.geom;
            let out_w = (g.crop_w & !1).max(2);
            let out_h = (g.crop_h & !1).max(2);
            let y_stride = out_w;
            let uv_stride = out_w;
            let y_offset = 0usize;
            let uv_offset = y_stride * out_h;
            let needed = uv_offset + uv_stride * (out_h / 2);

            if needed <= dst.len() {
                let src_stride = g.stride.max(out_w);
                let src_slice_h = g.slice_height.max(out_h);

                // Copy Y plane (cropped).
                for row in 0..out_h {
                    let s_off = (g.crop_top + row) * src_stride + g.crop_left;
                    let d_off = y_offset + row * y_stride;
                    if s_off + out_w <= src.len() {
                        dst[d_off..d_off + out_w].copy_from_slice(&src[s_off..s_off + out_w]);
                    }
                }

                if g.color_format == COLOR_FORMAT_YUV420_PLANAR {
                    // Planar I420 -> interleave U and V into NV12 UV plane.
                    let u_base = src_stride * src_slice_h;
                    let c_stride = src_stride / 2;
                    let c_slice_h = src_slice_h / 2;
                    let v_base = u_base + c_stride * c_slice_h;
                    let half_w = out_w / 2;
                    for row in 0..(out_h / 2) {
                        let u_row = u_base + (g.crop_top / 2 + row) * c_stride + g.crop_left / 2;
                        let v_row = v_base + (g.crop_top / 2 + row) * c_stride + g.crop_left / 2;
                        let d_row = uv_offset + row * uv_stride;
                        if u_row + half_w <= src.len() && v_row + half_w <= src.len() {
                            for x in 0..half_w {
                                dst[d_row + x * 2] = src[u_row + x];
                                dst[d_row + x * 2 + 1] = src[v_row + x];
                            }
                        }
                    }
                } else {
                    // Semi-planar NV12 (21, QTI linear NV12, Flexible).
                    let uv_base = src_stride * src_slice_h;
                    let crop_x_even = g.crop_left & !1;
                    for row in 0..(out_h / 2) {
                        let s_off = uv_base + (g.crop_top / 2 + row) * src_stride + crop_x_even;
                        let d_off = uv_offset + row * uv_stride;
                        if s_off + out_w <= src.len() {
                            dst[d_off..d_off + out_w].copy_from_slice(&src[s_off..s_off + out_w]);
                        }
                    }
                }
            }

            DecodedFrameMeta {
                pts_us,
                width: out_w as u32,
                height: out_h as u32,
                y_stride: y_stride as u32,
                uv_stride: uv_stride as u32,
                y_offset: y_offset as u32,
                uv_offset: uv_offset as u32,
                slot_idx: slot_idx as u32,
            }
        }

        pub fn flush(&mut self) -> io::Result<()> {
            let rc = unsafe { AMediaCodec_flush(self.codec) };
            self.eos_sent = false;
            if rc != AMEDIA_OK {
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    format!("AMediaCodec_flush failed: {rc}"),
                ));
            }
            Ok(())
        }
    }

    impl Drop for DecoderSession {
        fn drop(&mut self) {
            unsafe {
                AMediaCodec_stop(self.codec);
                AMediaCodec_delete(self.codec);
            }
        }
    }
}

#[cfg(not(target_os = "android"))]
mod backend {
    use super::*;

    pub fn probe_supported_codecs() -> u32 {
        CODEC_H264 | CODEC_HEVC | CODEC_VP9 | CODEC_AV1
    }

    pub struct DecoderSession {
        width: u32,
        height: u32,
        pending: VecDeque<(u64, u8)>,
    }

    impl DecoderSession {
        pub fn open(
            _codec_id: u32,
            width: u32,
            height: u32,
            _csd0: &[u8],
            _csd1: &[u8],
        ) -> io::Result<Self> {
            Ok(Self {
                width: width.max(16),
                height: height.max(16),
                pending: VecDeque::new(),
            })
        }

        pub fn queue_input(&mut self, pts_us: u64, _flags: u16, data: &[u8]) -> io::Result<()> {
            let luma = data.first().copied().unwrap_or(0x80);
            self.pending.push_back((pts_us, luma));
            Ok(())
        }

        pub fn dequeue_output(
            &mut self,
            pool: &mut SharedFramePool,
            _timeout_us: i64,
        ) -> io::Result<Option<DecodedFrameMeta>> {
            let Some((pts_us, luma)) = self.pending.pop_front() else {
                return Ok(None);
            };
            let w = (self.width & !1).max(2) as usize;
            let h = (self.height & !1).max(2) as usize;
            let (slot_idx, dst) = pool.alloc_slot();
            let y_size = w * h;
            let uv_size = w * (h / 2);
            if y_size + uv_size <= dst.len() {
                dst[..y_size].fill(luma);
                dst[y_size..y_size + uv_size].fill(128);
            }
            Ok(Some(DecodedFrameMeta {
                pts_us,
                width: w as u32,
                height: h as u32,
                y_stride: w as u32,
                uv_stride: w as u32,
                y_offset: 0,
                uv_offset: y_size as u32,
                slot_idx: slot_idx as u32,
            }))
        }

        pub fn flush(&mut self) -> io::Result<()> {
            self.pending.clear();
            Ok(())
        }
    }
}

pub struct VpuServerHandle {
    running: Arc<AtomicBool>,
    socket_path: PathBuf,
    thread: Option<JoinHandle<()>>,
}

impl VpuServerHandle {
    pub fn start(socket_path: PathBuf) -> io::Result<Self> {
        if let Some(parent) = socket_path.parent() {
            std::fs::create_dir_all(parent)?;
        }
        let _ = std::fs::remove_file(&socket_path);

        let listener = UnixListener::bind(&socket_path)?;
        listener.set_nonblocking(true)?;
        if let Ok(c_sock) = CString::new(socket_path.to_string_lossy().as_bytes()) {
            unsafe {
                libc::chmod(c_sock.as_ptr(), 0o666);
            }
        }

        // Warm codec capability cache early.
        let caps = backend::probe_supported_codecs();
        android_log::info(&format!(
            "VPU bridge listening on {} (codecs=0x{caps:x})",
            socket_path.display()
        ));

        let running = Arc::new(AtomicBool::new(true));
        let running_clone = Arc::clone(&running);
        let sock_clone = socket_path.clone();

        let thread = thread::Builder::new()
            .name("lar-vpu-bridge".to_string())
            .spawn(move || {
                while running_clone.load(Ordering::Relaxed) {
                    match listener.accept() {
                        Ok((stream, _)) => {
                            let r = Arc::clone(&running_clone);
                            let _ = thread::Builder::new()
                                .name("lar-vpu-client".to_string())
                                .spawn(move || handle_vpu_client(stream, r));
                        }
                        Err(ref e) if e.kind() == io::ErrorKind::WouldBlock => {
                            thread::sleep(Duration::from_millis(20));
                        }
                        Err(_) => break,
                    }
                }
                let _ = std::fs::remove_file(&sock_clone);
            })?;

        Ok(Self {
            running,
            socket_path,
            thread: Some(thread),
        })
    }

    pub fn socket_path(&self) -> &Path {
        &self.socket_path
    }

    pub fn shutdown(&mut self) {
        self.running.store(false, Ordering::Relaxed);
        if let Some(h) = self.thread.take() {
            let _ = h.join();
        }
    }
}

impl Drop for VpuServerHandle {
    fn drop(&mut self) {
        self.shutdown();
    }
}

struct ClientState {
    decoder: Option<backend::DecoderSession>,
    pool: Option<SharedFramePool>,
}

fn read_exact_running(
    stream: &mut UnixStream,
    buf: &mut [u8],
    running: &AtomicBool,
) -> io::Result<bool> {
    let mut off = 0usize;
    while off < buf.len() {
        if !running.load(Ordering::Relaxed) {
            return Ok(false);
        }
        match stream.read(&mut buf[off..]) {
            Ok(0) => return Ok(false),
            Ok(n) => off += n,
            Err(ref e)
                if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut =>
            {
                continue;
            }
            Err(e) => return Err(e),
        }
    }
    Ok(true)
}

fn write_reply(
    stream: &mut UnixStream,
    status: i32,
    aux: u32,
    payload: &[u8],
    fd_opt: Option<RawFd>,
) -> io::Result<()> {
    let mut hdr = [0u8; 12];
    hdr[0..4].copy_from_slice(&status.to_le_bytes());
    hdr[4..8].copy_from_slice(&aux.to_le_bytes());
    hdr[8..12].copy_from_slice(&(payload.len() as u32).to_le_bytes());

    if let Some(fd) = fd_opt {
        send_with_fd(stream.as_raw_fd(), &hdr, fd)?;
        if !payload.is_empty() {
            stream.write_all(payload)?;
        }
    } else {
        stream.write_all(&hdr)?;
        if !payload.is_empty() {
            stream.write_all(payload)?;
        }
    }
    Ok(())
}

fn send_with_fd(sock_fd: RawFd, data: &[u8], pass_fd: RawFd) -> io::Result<()> {
    let mut iov = libc::iovec {
        iov_base: data.as_ptr() as *mut libc::c_void,
        iov_len: data.len(),
    };
    let mut cmsg_buf = [0u8; unsafe { libc::CMSG_SPACE(std::mem::size_of::<RawFd>() as u32) as usize }];
    let mut msg: libc::msghdr = unsafe { std::mem::zeroed() };
    msg.msg_iov = &mut iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf.as_mut_ptr() as *mut libc::c_void;
    msg.msg_controllen = cmsg_buf.len() as _;

    unsafe {
        let cmsg = libc::CMSG_FIRSTHDR(&msg);
        (*cmsg).cmsg_level = libc::SOL_SOCKET;
        (*cmsg).cmsg_type = libc::SCM_RIGHTS;
        (*cmsg).cmsg_len = libc::CMSG_LEN(std::mem::size_of::<RawFd>() as u32) as _;
        std::ptr::copy_nonoverlapping(
            &pass_fd as *const RawFd as *const u8,
            libc::CMSG_DATA(cmsg),
            std::mem::size_of::<RawFd>(),
        );
    }

    let n = unsafe { libc::sendmsg(sock_fd, &msg, libc::MSG_NOSIGNAL) };
    if n < 0 {
        return Err(io::Error::last_os_error());
    }
    if (n as usize) < data.len() {
        return Err(io::Error::new(
            io::ErrorKind::WriteZero,
            "short sendmsg on VPU control fd reply",
        ));
    }
    Ok(())
}

fn encode_frame_meta(m: DecodedFrameMeta) -> [u8; 36] {
    let mut out = [0u8; 36];
    out[0..8].copy_from_slice(&m.pts_us.to_le_bytes());
    out[8..12].copy_from_slice(&m.width.to_le_bytes());
    out[12..16].copy_from_slice(&m.height.to_le_bytes());
    out[16..20].copy_from_slice(&m.y_stride.to_le_bytes());
    out[20..24].copy_from_slice(&m.uv_stride.to_le_bytes());
    out[24..28].copy_from_slice(&m.y_offset.to_le_bytes());
    out[28..32].copy_from_slice(&m.uv_offset.to_le_bytes());
    out[32..36].copy_from_slice(&m.slot_idx.to_le_bytes());
    out
}

fn handle_vpu_client(mut stream: UnixStream, running: Arc<AtomicBool>) {
    let _ = stream.set_read_timeout(Some(Duration::from_millis(500)));
    let _ = stream.set_write_timeout(Some(Duration::from_secs(5)));

    let mut state = ClientState {
        decoder: None,
        pool: None,
    };
    let mut req_hdr = [0u8; 12];
    let mut payload = Vec::<u8>::new();

    while running.load(Ordering::Relaxed) {
        match read_exact_running(&mut stream, &mut req_hdr, &running) {
            Ok(true) => {}
            _ => break,
        }

        let magic = u32::from_le_bytes(req_hdr[0..4].try_into().unwrap());
        let cmd = u16::from_le_bytes(req_hdr[4..6].try_into().unwrap());
        let flags = u16::from_le_bytes(req_hdr[6..8].try_into().unwrap());
        let payload_len = u32::from_le_bytes(req_hdr[8..12].try_into().unwrap()) as usize;

        if magic != PROTOCOL_MAGIC || payload_len > MAX_REQUEST_PAYLOAD {
            let _ = write_reply(&mut stream, STATUS_ERR_BAD_REQ, 0, &[], None);
            break;
        }

        payload.resize(payload_len, 0);
        if payload_len > 0 {
            match read_exact_running(&mut stream, &mut payload, &running) {
                Ok(true) => {}
                _ => break,
            }
        }

        let send_res = match cmd {
            CMD_QUERY_CAPS => {
                let mask = backend::probe_supported_codecs();
                let mut body = [0u8; 8];
                body[0..4].copy_from_slice(&4096u32.to_le_bytes());
                body[4..8].copy_from_slice(&2160u32.to_le_bytes());
                write_reply(&mut stream, STATUS_OK, mask, &body, None)
            }
            CMD_OPEN_SESSION => {
                if payload.len() < 20 {
                    write_reply(&mut stream, STATUS_ERR_BAD_REQ, 0, &[], None)
                } else {
                    let codec_id = u32::from_le_bytes(payload[0..4].try_into().unwrap());
                    let width = u32::from_le_bytes(payload[4..8].try_into().unwrap());
                    let height = u32::from_le_bytes(payload[8..12].try_into().unwrap());
                    let csd0_len = u32::from_le_bytes(payload[12..16].try_into().unwrap()) as usize;
                    let csd1_len = u32::from_le_bytes(payload[16..20].try_into().unwrap()) as usize;
                    if 20 + csd0_len + csd1_len > payload.len() {
                        write_reply(&mut stream, STATUS_ERR_BAD_REQ, 0, &[], None)
                    } else {
                        let csd0 = &payload[20..20 + csd0_len];
                        let csd1 = &payload[20 + csd0_len..20 + csd0_len + csd1_len];
                        // Close previous session if re-opening on the same connection.
                        state.decoder = None;
                        state.pool = None;

                        match (
                            SharedFramePool::new(width, height),
                            backend::DecoderSession::open(codec_id, width, height, csd0, csd1),
                        ) {
                            (Ok(pool), Ok(dec)) => {
                                let fd = pool.fd;
                                let mut body = [0u8; 12];
                                body[0..4].copy_from_slice(&(pool.slot_size as u32).to_le_bytes());
                                body[4..8].copy_from_slice(&(MAX_SLOTS as u32).to_le_bytes());
                                body[8..12].copy_from_slice(&(pool.total_size as u32).to_le_bytes());
                                state.pool = Some(pool);
                                state.decoder = Some(dec);
                                write_reply(&mut stream, STATUS_OK, 1, &body, Some(fd))
                            }
                            (Err(e), _) | (_, Err(e)) => {
                                android_log::warn(&format!("CMD_OPEN_SESSION failed: {e}"));
                                write_reply(&mut stream, STATUS_ERR_CODEC, 0, &[], None)
                            }
                        }
                    }
                }
            }
            CMD_DECODE_FRAME => {
                if payload.len() < 8 {
                    write_reply(&mut stream, STATUS_ERR_BAD_REQ, 0, &[], None)
                } else if let (Some(dec), Some(pool)) =
                    (state.decoder.as_mut(), state.pool.as_mut())
                {
                    let pts_us = u64::from_le_bytes(payload[0..8].try_into().unwrap());
                    let data = &payload[8..];
                    match dec.queue_input(pts_us, flags, data) {
                        Ok(()) => {
                            if (flags & DECODE_FLAG_NO_OUTPUT) != 0 {
                                // Invisible reference frame (e.g. VP9/AV1 show_frame=0):
                                // queued to VPU DPB; do not stall waiting for visible output.
                                write_reply(&mut stream, STATUS_NEED_MORE_DATA, 0, &[], None)
                            } else {
                                let wait_us = if (flags & DECODE_FLAG_EOS) != 0 {
                                    40_000
                                } else {
                                    3_000
                                };
                                match dec.dequeue_output(pool, wait_us) {
                                    Ok(Some(meta)) => {
                                        let body = encode_frame_meta(meta);
                                        write_reply(&mut stream, STATUS_OK, 1, &body, None)
                                    }
                                    Ok(None) => {
                                        write_reply(&mut stream, STATUS_NEED_MORE_DATA, 0, &[], None)
                                    }
                                    Err(e) => {
                                        android_log::warn(&format!("dequeue_output failed: {e}"));
                                        write_reply(&mut stream, STATUS_ERR_CODEC, 0, &[], None)
                                    }
                                }
                            }
                        }
                        Err(e) => {
                            android_log::warn(&format!("queue_input failed: {e}"));
                            write_reply(&mut stream, STATUS_ERR_CODEC, 0, &[], None)
                        }
                    }
                } else {
                    write_reply(&mut stream, STATUS_ERR_NO_SESSION, 0, &[], None)
                }
            }
            CMD_POLL_OUTPUT => {
                let wait_ms = if payload.len() >= 4 {
                    u32::from_le_bytes(payload[0..4].try_into().unwrap()).min(200)
                } else {
                    15
                };
                if let (Some(dec), Some(pool)) = (state.decoder.as_mut(), state.pool.as_mut()) {
                    if (flags & DECODE_FLAG_EOS) != 0 {
                        let _ = dec.queue_input(0, DECODE_FLAG_EOS, &[]);
                    }
                    match dec.dequeue_output(pool, (wait_ms as i64) * 1_000) {
                        Ok(Some(meta)) => {
                            let body = encode_frame_meta(meta);
                            write_reply(&mut stream, STATUS_OK, 1, &body, None)
                        }
                        Ok(None) => write_reply(&mut stream, STATUS_NEED_MORE_DATA, 0, &[], None),
                        Err(e) => {
                            android_log::warn(&format!("CMD_POLL_OUTPUT failed: {e}"));
                            write_reply(&mut stream, STATUS_ERR_CODEC, 0, &[], None)
                        }
                    }
                } else {
                    write_reply(&mut stream, STATUS_ERR_NO_SESSION, 0, &[], None)
                }
            }
            CMD_FLUSH => {
                if let Some(dec) = state.decoder.as_mut() {
                    match dec.flush() {
                        Ok(()) => write_reply(&mut stream, STATUS_OK, 0, &[], None),
                        Err(_) => write_reply(&mut stream, STATUS_ERR_CODEC, 0, &[], None),
                    }
                } else {
                    write_reply(&mut stream, STATUS_ERR_NO_SESSION, 0, &[], None)
                }
            }
            CMD_CLOSE_SESSION => {
                state.decoder = None;
                state.pool = None;
                write_reply(&mut stream, STATUS_OK, 0, &[], None)
            }
            _ => write_reply(&mut stream, STATUS_ERR_BAD_REQ, 0, &[], None),
        };

        if send_res.is_err() {
            break;
        }
    }
}
