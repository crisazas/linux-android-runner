use std::fs::OpenOptions;
use std::io;
use std::os::unix::fs::FileExt;

const PAGE_SIZE: usize = 4096;

/// Read a NUL-terminated C string from a remote process's address space.
/// Uses `process_vm_readv` in page-aligned chunks so reads never cross into an
/// unmapped adjacent page, with `/proc/<pid>/mem` as a fallback.
pub fn read_c_string(pid: u32, addr: u64, max_len: usize) -> io::Result<String> {
    if addr == 0 {
        return Err(io::Error::from_raw_os_error(libc::EFAULT));
    }

    let mut out = Vec::with_capacity(128);
    let mut cur = addr as usize;

    while out.len() < max_len {
        let page_rem = PAGE_SIZE - (cur % PAGE_SIZE);
        let chunk_len = page_rem.min(max_len - out.len()).min(512);
        let mut buf = [0u8; 512];
        let n = read_remote_bytes(pid, cur, &mut buf[..chunk_len])?;
        if n == 0 {
            return Err(io::Error::from_raw_os_error(libc::EFAULT));
        }
        if let Some(nul) = buf[..n].iter().position(|&b| b == 0) {
            out.extend_from_slice(&buf[..nul]);
            return Ok(String::from_utf8_lossy(&out).into_owned());
        }
        out.extend_from_slice(&buf[..n]);
        cur += n;
    }

    Err(io::Error::from_raw_os_error(libc::ENAMETOOLONG))
}

pub fn read_u64(pid: u32, addr: u64) -> io::Result<u64> {
    if addr == 0 {
        return Err(io::Error::from_raw_os_error(libc::EFAULT));
    }
    let mut buf = [0u8; 8];
    let n = read_remote_bytes(pid, addr as usize, &mut buf)?;
    if n < 8 {
        return Err(io::Error::from_raw_os_error(libc::EFAULT));
    }
    Ok(u64::from_ne_bytes(buf))
}

pub fn read_remote_bytes(pid: u32, addr: usize, buf: &mut [u8]) -> io::Result<usize> {
    let local = libc::iovec {
        iov_base: buf.as_mut_ptr() as *mut libc::c_void,
        iov_len: buf.len(),
    };
    let remote = libc::iovec {
        iov_base: addr as *mut libc::c_void,
        iov_len: buf.len(),
    };

    // SAFETY: `local` points to valid mutable buffer `buf` for this call.
    let res = unsafe { libc::process_vm_readv(pid as libc::pid_t, &local, 1, &remote, 1, 0) };
    if res >= 0 {
        return Ok(res as usize);
    }

    let err = io::Error::last_os_error();
    if matches!(err.raw_os_error(), Some(libc::ENOSYS | libc::EPERM)) {
        let mem = OpenOptions::new()
            .read(true)
            .open(format!("/proc/{pid}/mem"))?;
        return mem.read_at(buf, addr as u64);
    }
    Err(err)
}

pub fn write_remote_bytes(pid: u32, addr: u64, data: &[u8]) -> io::Result<()> {
    if addr == 0 {
        return Err(io::Error::from_raw_os_error(libc::EFAULT));
    }
    if data.is_empty() {
        return Ok(());
    }

    let local = libc::iovec {
        iov_base: data.as_ptr() as *mut libc::c_void,
        iov_len: data.len(),
    };
    let remote = libc::iovec {
        iov_base: addr as usize as *mut libc::c_void,
        iov_len: data.len(),
    };

    // SAFETY: `local` points to valid immutable slice `data` for this call.
    let res = unsafe { libc::process_vm_writev(pid as libc::pid_t, &local, 1, &remote, 1, 0) };
    if res as usize == data.len() {
        return Ok(());
    }
    if res >= 0 {
        return Err(io::Error::from_raw_os_error(libc::EFAULT));
    }

    let err = io::Error::last_os_error();
    if matches!(err.raw_os_error(), Some(libc::ENOSYS | libc::EPERM)) {
        let mem = OpenOptions::new()
            .write(true)
            .open(format!("/proc/{pid}/mem"))?;
        mem.write_all_at(data, addr)?;
        return Ok(());
    }
    Err(err)
}
