use std::io::{self, Read};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread::{self, JoinHandle};
use std::time::Duration;

const MAGIC: &[u8; 4] = b"LARA";
const FMT_PCM_I16: u16 = 1;
const FMT_PCM_F32: u16 = 2;

#[cfg(target_os = "android")]
mod aaudio {
    use super::*;
    use std::ffi::c_void;

    #[repr(C)]
    struct AAudioStreamBuilder {
        _private: [u8; 0],
    }

    #[repr(C)]
    struct AAudioStream {
        _private: [u8; 0],
    }

    const AAUDIO_OK: i32 = 0;
    const AAUDIO_DIRECTION_OUTPUT: i32 = 0;
    const AAUDIO_SHARING_MODE_SHARED: i32 = 1;
    const AAUDIO_FORMAT_PCM_I16: i32 = 1;
    const AAUDIO_FORMAT_PCM_FLOAT: i32 = 2;
    const AAUDIO_PERFORMANCE_MODE_LOW_LATENCY: i32 = 12;

    #[link(name = "aaudio")]
    extern "C" {
        fn AAudio_createStreamBuilder(builder: *mut *mut AAudioStreamBuilder) -> i32;
        fn AAudioStreamBuilder_setDirection(builder: *mut AAudioStreamBuilder, direction: i32);
        fn AAudioStreamBuilder_setSharingMode(builder: *mut AAudioStreamBuilder, sharing_mode: i32);
        fn AAudioStreamBuilder_setSampleRate(builder: *mut AAudioStreamBuilder, sample_rate: i32);
        fn AAudioStreamBuilder_setChannelCount(builder: *mut AAudioStreamBuilder, channel_count: i32);
        fn AAudioStreamBuilder_setFormat(builder: *mut AAudioStreamBuilder, format: i32);
        fn AAudioStreamBuilder_setPerformanceMode(builder: *mut AAudioStreamBuilder, mode: i32);
        fn AAudioStreamBuilder_openStream(
            builder: *mut AAudioStreamBuilder,
            stream: *mut *mut AAudioStream,
        ) -> i32;
        fn AAudioStreamBuilder_delete(builder: *mut AAudioStreamBuilder) -> i32;
        fn AAudioStream_requestStart(stream: *mut AAudioStream) -> i32;
        fn AAudioStream_requestStop(stream: *mut AAudioStream) -> i32;
        fn AAudioStream_close(stream: *mut AAudioStream) -> i32;
        fn AAudioStream_write(
            stream: *mut AAudioStream,
            buffer: *const c_void,
            num_frames: i32,
            timeout_nanoseconds: i64,
        ) -> i32;
    }

    pub struct OutputStream {
        stream: *mut AAudioStream,
        bytes_per_frame: usize,
    }

    impl OutputStream {
        pub fn open(sample_rate: u32, channels: u16, format: u16) -> io::Result<Self> {
            let mut builder: *mut AAudioStreamBuilder = std::ptr::null_mut();
            let rc = unsafe { AAudio_createStreamBuilder(&mut builder) };
            if rc != AAUDIO_OK || builder.is_null() {
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    format!("AAudio_createStreamBuilder failed: {rc}"),
                ));
            }

            let aa_fmt = if format == FMT_PCM_F32 {
                AAUDIO_FORMAT_PCM_FLOAT
            } else {
                AAUDIO_FORMAT_PCM_I16
            };
            let sample_bytes = if format == FMT_PCM_F32 { 4 } else { 2 };
            let ch = channels.clamp(1, 2);
            let sr = sample_rate.clamp(8000, 192_000) as i32;

            unsafe {
                AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
                AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
                AAudioStreamBuilder_setSampleRate(builder, sr);
                AAudioStreamBuilder_setChannelCount(builder, ch as i32);
                AAudioStreamBuilder_setFormat(builder, aa_fmt);
                AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
            }

            let mut stream: *mut AAudioStream = std::ptr::null_mut();
            let open_rc = unsafe { AAudioStreamBuilder_openStream(builder, &mut stream) };
            unsafe {
                AAudioStreamBuilder_delete(builder);
            }
            if open_rc != AAUDIO_OK || stream.is_null() {
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    format!("AAudioStreamBuilder_openStream failed: {open_rc}"),
                ));
            }

            let start_rc = unsafe { AAudioStream_requestStart(stream) };
            if start_rc != AAUDIO_OK {
                unsafe {
                    AAudioStream_close(stream);
                }
                return Err(io::Error::new(
                    io::ErrorKind::Other,
                    format!("AAudioStream_requestStart failed: {start_rc}"),
                ));
            }

            Ok(Self {
                stream,
                bytes_per_frame: (ch as usize) * sample_bytes,
            })
        }

        pub fn write_pcm(&mut self, bytes: &[u8]) -> io::Result<()> {
            let frames = bytes.len() / self.bytes_per_frame;
            if frames == 0 {
                return Ok(());
            }
            let mut offset_frames = 0usize;
            while offset_frames < frames {
                let ptr = unsafe { bytes.as_ptr().add(offset_frames * self.bytes_per_frame) };
                let rem = (frames - offset_frames) as i32;
                let written = unsafe {
                    AAudioStream_write(
                        self.stream,
                        ptr as *const c_void,
                        rem,
                        200_000_000, // 200ms timeout
                    )
                };
                if written < 0 {
                    return Err(io::Error::new(
                        io::ErrorKind::BrokenPipe,
                        format!("AAudioStream_write error: {written}"),
                    ));
                }
                if written == 0 {
                    break;
                }
                offset_frames += written as usize;
            }
            Ok(())
        }
    }

    impl Drop for OutputStream {
        fn drop(&mut self) {
            unsafe {
                AAudioStream_requestStop(self.stream);
                AAudioStream_close(self.stream);
            }
        }
    }
}

#[cfg(not(target_os = "android"))]
mod aaudio {
    use super::*;

    pub struct OutputStream {
        pub total_bytes: usize,
    }

    impl OutputStream {
        pub fn open(_sample_rate: u32, _channels: u16, _format: u16) -> io::Result<Self> {
            Ok(Self { total_bytes: 0 })
        }

        pub fn write_pcm(&mut self, bytes: &[u8]) -> io::Result<()> {
            self.total_bytes += bytes.len();
            Ok(())
        }
    }
}

pub struct AudioServerHandle {
    running: Arc<AtomicBool>,
    socket_path: PathBuf,
    pipe_path: PathBuf,
    thread: Option<JoinHandle<()>>,
    pipe_thread: Option<JoinHandle<()>>,
}

impl AudioServerHandle {
    pub fn start(socket_path: PathBuf) -> io::Result<Self> {
        if let Some(parent) = socket_path.parent() {
            std::fs::create_dir_all(parent)?;
        }
        let _ = std::fs::remove_file(&socket_path);

        let listener = UnixListener::bind(&socket_path)?;
        listener.set_nonblocking(true)?;
        if let Ok(c_sock) = std::ffi::CString::new(socket_path.to_string_lossy().as_bytes()) {
            unsafe {
                libc::chmod(c_sock.as_ptr(), 0o666);
            }
        }

        // Also expose a named FIFO (`audio-pipe`) for standard Linux PulseAudio
        // (`module-pipe-sink`) and ALSA (`pcm.file`) sinks in 48 kHz stereo S16_LE.
        let pipe_path = socket_path
            .parent()
            .unwrap_or_else(|| Path::new("/tmp"))
            .join("audio-pipe");
        let _ = std::fs::remove_file(&pipe_path);
        let pipe_ok = if let Ok(c_pipe) = std::ffi::CString::new(pipe_path.to_string_lossy().as_bytes()) {
            let rc = unsafe { libc::mkfifo(c_pipe.as_ptr(), 0o666) };
            if rc == 0 {
                unsafe {
                    libc::chmod(c_pipe.as_ptr(), 0o666);
                }
                true
            } else {
                false
            }
        } else {
            false
        };

        let running = Arc::new(AtomicBool::new(true));
        let running_clone = Arc::clone(&running);
        let sock_clone = socket_path.clone();

        let thread = thread::Builder::new()
            .name("lar-aaudio-bridge".to_string())
            .spawn(move || {
                while running_clone.load(Ordering::Relaxed) {
                    match listener.accept() {
                        Ok((stream, _)) => {
                            let r = Arc::clone(&running_clone);
                            let _ = thread::Builder::new()
                                .name("lar-aaudio-client".to_string())
                                .spawn(move || handle_audio_client(stream, r));
                        }
                        Err(ref e) if e.kind() == io::ErrorKind::WouldBlock => {
                            thread::sleep(Duration::from_millis(25));
                        }
                        Err(_) => break,
                    }
                }
                let _ = std::fs::remove_file(&sock_clone);
            })?;

        let pipe_thread = if pipe_ok {
            let r_pipe = Arc::clone(&running);
            let p_clone = pipe_path.clone();
            thread::Builder::new()
                .name("lar-aaudio-pipe".to_string())
                .spawn(move || {
                    run_audio_pipe_loop(&p_clone, r_pipe);
                    let _ = std::fs::remove_file(&p_clone);
                })
                .ok()
        } else {
            None
        };

        Ok(Self {
            running,
            socket_path,
            pipe_path,
            thread: Some(thread),
            pipe_thread,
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
        if let Some(h) = self.pipe_thread.take() {
            let _ = h.join();
        }
        let _ = std::fs::remove_file(&self.pipe_path);
    }
}

impl Drop for AudioServerHandle {
    fn drop(&mut self) {
        self.shutdown();
    }
}

fn handle_audio_client(mut stream: UnixStream, running: Arc<AtomicBool>) {
    let _ = stream.set_read_timeout(Some(Duration::from_millis(500)));
    let mut hdr = [0u8; 12];
    let mut read_hdr = 0usize;
    while read_hdr < 4 && running.load(Ordering::Relaxed) {
        match stream.read(&mut hdr[read_hdr..4]) {
            Ok(0) => return,
            Ok(n) => read_hdr += n,
            Err(ref e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => continue,
            Err(_) => return,
        }
    }

    let (sample_rate, channels, format, initial_pcm) = if &hdr[0..4] == MAGIC {
        while read_hdr < 12 && running.load(Ordering::Relaxed) {
            match stream.read(&mut hdr[read_hdr..12]) {
                Ok(0) => return,
                Ok(n) => read_hdr += n,
                Err(ref e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => continue,
                Err(_) => return,
            }
        }
        let sr = u32::from_le_bytes(hdr[4..8].try_into().unwrap());
        let ch = u16::from_le_bytes(hdr[8..10].try_into().unwrap());
        let fmt = u16::from_le_bytes(hdr[10..12].try_into().unwrap());
        (sr, ch, fmt, Vec::new())
    } else {
        // Headerless raw PCM fallback: 48000 Hz, stereo, S16LE.
        (48_000, 2, FMT_PCM_I16, hdr[0..4].to_vec())
    };

    let Ok(mut out) = aaudio::OutputStream::open(sample_rate, channels, format) else {
        return;
    };

    let sample_bytes = if format == FMT_PCM_F32 { 4 } else { 2 };
    let frame_bytes = (channels.clamp(1, 2) as usize) * sample_bytes;
    let mut pending = initial_pcm;
    let mut buf = [0u8; 4096];

    while running.load(Ordering::Relaxed) {
        match stream.read(&mut buf) {
            Ok(0) => break,
            Ok(n) => {
                pending.extend_from_slice(&buf[..n]);
                let usable = (pending.len() / frame_bytes) * frame_bytes;
                if usable > 0 {
                    if out.write_pcm(&pending[..usable]).is_err() {
                        break;
                    }
                    pending.drain(..usable);
                }
            }
            Err(ref e) if e.kind() == io::ErrorKind::WouldBlock || e.kind() == io::ErrorKind::TimedOut => continue,
            Err(_) => break,
        }
    }
}

/// Continuously reads raw 48 kHz stereo S16_LE PCM from a named FIFO (`audio-pipe`)
/// fed by PulseAudio `module-pipe-sink` or ALSA `pcm.file`, opening AAudio on demand.
fn run_audio_pipe_loop(pipe_path: &Path, running: Arc<AtomicBool>) {
    let Ok(c_pipe) = std::ffi::CString::new(pipe_path.to_string_lossy().as_bytes()) else {
        return;
    };
    // Open O_RDWR | O_NONBLOCK so read() never spins on EOF when no writer is attached,
    // and poll() wakes cleanly as soon as any PulseAudio/ALSA client writes PCM bytes.
    let fd = unsafe {
        libc::open(
            c_pipe.as_ptr(),
            libc::O_RDWR | libc::O_NONBLOCK | libc::O_CLOEXEC,
        )
    };
    if fd < 0 {
        return;
    }
    // Expand Linux pipe capacity so PulseAudio / Firefox audio bursts never stall writers.
    #[cfg(target_os = "android")]
    unsafe {
        const F_SETPIPE_SZ: libc::c_int = 1031;
        libc::fcntl(fd, F_SETPIPE_SZ, 262_144 as libc::c_int);
    }

    const FRAME_BYTES: usize = 4; // stereo * 16-bit
    let mut out: Option<aaudio::OutputStream> = None;
    let mut idle_ticks: u32 = 0;
    let mut pending = Vec::<u8>::with_capacity(32768);
    let mut buf = [0u8; 16384];

    while running.load(Ordering::Relaxed) {
        let mut pfd = libc::pollfd {
            fd,
            events: libc::POLLIN,
            revents: 0,
        };
        let rc = unsafe { libc::poll(&mut pfd, 1, 50) };
        if rc <= 0 {
            if out.is_some() {
                idle_ticks += 1;
                if idle_ticks >= 12 {
                    // Release AAudio output after ~600ms of silence to save power.
                    out = None;
                    pending.clear();
                    idle_ticks = 0;
                }
            }
            continue;
        }
        if (pfd.revents & libc::POLLIN) == 0 {
            continue;
        }
        let n = unsafe { libc::read(fd, buf.as_mut_ptr() as *mut libc::c_void, buf.len()) };
        if n <= 0 {
            continue;
        }
        idle_ticks = 0;
        pending.extend_from_slice(&buf[..n as usize]);
        let usable = (pending.len() / FRAME_BYTES) * FRAME_BYTES;
        if usable == 0 {
            continue;
        }
        if out.is_none() {
            out = aaudio::OutputStream::open(48_000, 2, FMT_PCM_I16).ok();
        }
        if let Some(ref mut stream) = out {
            if stream.write_pcm(&pending[..usable]).is_err() {
                out = None;
            }
        }
        pending.drain(..usable);
    }

    unsafe {
        libc::close(fd);
    }
}
