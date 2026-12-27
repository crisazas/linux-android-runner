pub mod ahb;
pub mod android_window;
pub mod audio_bridge;
pub mod compositor;
pub mod egl_presenter;
pub mod jni_bridge;
pub mod root_relay;
pub mod vpu_bridge;
pub mod xkb_keymap;

#[cfg(test)]
mod tests {
    use std::io::{Read, Write};
    use std::os::fd::AsRawFd;
    use std::os::unix::net::UnixStream;
    use std::sync::Arc;
    use std::time::Duration;

    use crate::audio_bridge::AudioServerHandle;
    use crate::compositor::{CompositorHandle, WindowEventCallback};
    use crate::vpu_bridge::{VpuServerHandle, CODEC_H264};

    struct NoopCallback;
    impl WindowEventCallback for NoopCallback {
        fn on_toplevel_created(&self, _window_id: u64, _title: &str, _app_id: &str) {}
        fn on_toplevel_title_changed(&self, _window_id: u64, _title: &str) {}
        fn on_toplevel_closed(&self, _window_id: u64) {}
    }

    #[test]
    fn wayland_server_binds_and_accepts_client_connection() {
        let sock = std::env::temp_dir().join(format!("lar-wl-test-{}.sock", std::process::id()));
        let mut handle =
            CompositorHandle::start(sock.clone(), 1080, 2340, 120_000, Arc::new(NoopCallback)).unwrap();

        let stream = UnixStream::connect(&sock).expect("connect to Wayland socket");
        stream
            .set_read_timeout(Some(Duration::from_millis(200)))
            .unwrap();
        drop(stream);

        handle.shutdown();
        assert!(!sock.exists());
    }

    #[test]
    fn audio_bridge_accepts_lara_pcm_stream() {
        let sock =
            std::env::temp_dir().join(format!("lar-audio-test-{}.sock", std::process::id()));
        let mut audio = AudioServerHandle::start(sock.clone()).unwrap();

        let mut stream = UnixStream::connect(&sock).expect("connect to audio socket");
        let mut pkt = Vec::new();
        pkt.extend_from_slice(b"LARA");
        pkt.extend_from_slice(&48_000u32.to_le_bytes());
        pkt.extend_from_slice(&2u16.to_le_bytes());
        pkt.extend_from_slice(&1u16.to_le_bytes());
        pkt.extend_from_slice(&[0u8; 256]);
        stream.write_all(&pkt).unwrap();
        drop(stream);

        audio.shutdown();
        assert!(!sock.exists());
    }

    #[test]
    fn vpu_bridge_opens_shared_memfd_session_and_decodes_frame() {
        let sock = std::env::temp_dir().join(format!("lar-vpu-test-{}.sock", std::process::id()));
        let mut vpu = VpuServerHandle::start(sock.clone()).unwrap();

        let mut stream = UnixStream::connect(&sock).expect("connect to VPU socket");
        stream
            .set_read_timeout(Some(Duration::from_secs(2)))
            .unwrap();

        // 1. CMD_QUERY_CAPS
        let mut req = [0u8; 12];
        req[0..4].copy_from_slice(&0x5650_5531u32.to_le_bytes());
        req[4..6].copy_from_slice(&1u16.to_le_bytes());
        stream.write_all(&req).unwrap();

        let mut rep = [0u8; 12];
        stream.read_exact(&mut rep).unwrap();
        assert_eq!(i32::from_le_bytes(rep[0..4].try_into().unwrap()), 0);
        let mask = u32::from_le_bytes(rep[4..8].try_into().unwrap());
        assert_ne!(mask & CODEC_H264, 0);
        let mut caps_body = [0u8; 8];
        stream.read_exact(&mut caps_body).unwrap();

        // 2. CMD_OPEN_SESSION (64x64 H.264) -> expects shared memfd via SCM_RIGHTS
        let mut open_payload = [0u8; 20];
        open_payload[0..4].copy_from_slice(&CODEC_H264.to_le_bytes());
        open_payload[4..8].copy_from_slice(&64u32.to_le_bytes());
        open_payload[8..12].copy_from_slice(&64u32.to_le_bytes());
        req[4..6].copy_from_slice(&2u16.to_le_bytes());
        req[8..12].copy_from_slice(&(open_payload.len() as u32).to_le_bytes());
        stream.write_all(&req).unwrap();
        stream.write_all(&open_payload).unwrap();

        let mut iov = libc::iovec {
            iov_base: rep.as_mut_ptr() as *mut libc::c_void,
            iov_len: rep.len(),
        };
        let mut cmsg_buf =
            [0u8; unsafe { libc::CMSG_SPACE(std::mem::size_of::<i32>() as u32) as usize }];
        let mut msg: libc::msghdr = unsafe { std::mem::zeroed() };
        msg.msg_iov = &mut iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsg_buf.as_mut_ptr() as *mut libc::c_void;
        msg.msg_controllen = cmsg_buf.len() as _;
        let n = unsafe { libc::recvmsg(stream.as_raw_fd(), &mut msg, 0) };
        assert_eq!(n, 12);
        assert_eq!(i32::from_le_bytes(rep[0..4].try_into().unwrap()), 0);
        let mut memfd: i32 = -1;
        unsafe {
            let cmsg = libc::CMSG_FIRSTHDR(&msg);
            assert!(!cmsg.is_null());
            std::ptr::copy_nonoverlapping(
                libc::CMSG_DATA(cmsg),
                &mut memfd as *mut i32 as *mut u8,
                std::mem::size_of::<i32>(),
            );
        }
        assert!(memfd >= 0);

        let mut open_body = [0u8; 12];
        stream.read_exact(&mut open_body).unwrap();
        let slot_size = u32::from_le_bytes(open_body[0..4].try_into().unwrap()) as usize;
        let total_size = u32::from_le_bytes(open_body[8..12].try_into().unwrap()) as usize;
        assert!(slot_size >= 64 * 64 * 3 / 2);

        // 3. CMD_DECODE_FRAME -> writes luma=0xAB into shared memfd slot 0
        let mut dec_payload = vec![0u8; 12];
        dec_payload[0..8].copy_from_slice(&42_000u64.to_le_bytes());
        dec_payload[8..12].copy_from_slice(&[0xAB, 0x00, 0x00, 0x01]);
        req[4..6].copy_from_slice(&3u16.to_le_bytes());
        req[8..12].copy_from_slice(&(dec_payload.len() as u32).to_le_bytes());
        stream.write_all(&req).unwrap();
        stream.write_all(&dec_payload).unwrap();

        stream.read_exact(&mut rep).unwrap();
        assert_eq!(i32::from_le_bytes(rep[0..4].try_into().unwrap()), 0);
        let mut meta = [0u8; 36];
        stream.read_exact(&mut meta).unwrap();
        assert_eq!(u64::from_le_bytes(meta[0..8].try_into().unwrap()), 42_000);
        assert_eq!(u32::from_le_bytes(meta[8..12].try_into().unwrap()), 64);
        assert_eq!(u32::from_le_bytes(meta[12..16].try_into().unwrap()), 64);

        let ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                total_size,
                libc::PROT_READ,
                libc::MAP_SHARED,
                memfd,
                0,
            )
        };
        assert_ne!(ptr, libc::MAP_FAILED);
        let bytes = unsafe { std::slice::from_raw_parts(ptr as *const u8, slot_size) };
        assert_eq!(bytes[0], 0xAB);
        assert_eq!(bytes[64 * 64], 128);
        unsafe {
            libc::munmap(ptr, total_size);
            libc::close(memfd);
        }

        drop(stream);
        vpu.shutdown();
        assert!(!sock.exists());
    }

    #[test]
    fn fit_rect_preserves_aspect_ratio_without_stretching() {
        use crate::egl_presenter::compute_fit_rect;

        // Exact match (maximized app): full viewport with zero borders.
        assert_eq!(compute_fit_rect(1080, 2192, 1080, 2192), (0, 0, 1080, 2192));

        // 4:3 mpv pseudo-gui (640x480) on 1080x2192 portrait phone: letterboxed vertically, exact 4:3.
        assert_eq!(compute_fit_rect(1080, 2192, 640, 480), (0, 691, 1080, 810));

        // 16:9 landscape video (1280x720) on 1080x2192 portrait phone: exact 16:9 centered.
        assert_eq!(compute_fit_rect(1080, 2192, 1280, 720), (0, 792, 1080, 608));

        // Portrait buffer (1080x2192) during soft-keyboard shrink (1080x1100): pillarboxed horizontally.
        let (x, y, w, h) = compute_fit_rect(1080, 1100, 1080, 2192);
        assert_eq!(y, 0);
        assert_eq!(h, 1100);
        assert!(x > 0 && w < 1080);
    }
}
