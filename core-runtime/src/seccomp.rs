use std::io;
use std::mem::{size_of, zeroed};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};

// Seccomp syscall operations & flags (linux/seccomp.h)
pub const SECCOMP_SET_MODE_FILTER: libc::c_ulong = 1;
pub const SECCOMP_GET_NOTIF_SIZES: libc::c_ulong = 3;
pub const SECCOMP_FILTER_FLAG_NEW_LISTENER: libc::c_ulong = 1 << 3;

// Seccomp return actions
pub const SECCOMP_RET_USER_NOTIF: u32 = 0x7fc0_0000;
pub const SECCOMP_RET_ALLOW: u32 = 0x7fff_0000;

// Seccomp notification response flags
pub const SECCOMP_USER_NOTIF_FLAG_CONTINUE: u32 = 1 << 0;

// Seccomp ADDFD flags (Linux 5.14+)
pub const SECCOMP_ADDFD_FLAG_SEND: u32 = 1 << 1;

// BPF instruction constants (linux/filter.h)
const BPF_LD: u16 = 0x00;
const BPF_W: u16 = 0x00;
const BPF_ABS: u16 = 0x20;
const BPF_JMP: u16 = 0x05;
const BPF_JEQ: u16 = 0x10;
const BPF_K: u16 = 0x00;
const BPF_RET: u16 = 0x06;

// Offsets inside struct seccomp_data
const OFFSET_NR: u32 = 0;
const OFFSET_ARCH: u32 = 4;
const OFFSET_ARG0_LO: u32 = 16;
const OFFSET_ARG0_HI: u32 = 20;

/// Sentinel `dirfd` value passed by `liblar_exec_shim.so` when a `*at()` syscall has
/// already been translated in userspace to an absolute host path inside `LAR_ROOTFS`.
/// POSIX / Linux `fs/namei.c` ignores `dirfd` whenever `pathname` is absolute, so our
/// own `seccomp_unotify` BPF filter can immediately `SECCOMP_RET_ALLOW` with zero trap
/// overhead while Android's Zygote seccomp + SELinux policies still enforce all rules.
pub const LAR_BYPASS_DIRFD: i32 = -10001;
const LAR_BYPASS_DIRFD_LO: u32 = LAR_BYPASS_DIRFD as u32;
const LAR_BYPASS_DIRFD_HI: u32 = 0xffff_ffff;

#[cfg(target_arch = "x86_64")]
pub const AUDIT_ARCH_CURRENT: u32 = 0xC000_003E; // AUDIT_ARCH_X86_64

#[cfg(target_arch = "aarch64")]
pub const AUDIT_ARCH_CURRENT: u32 = 0xC000_00B7; // AUDIT_ARCH_AARCH64

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct SockFilter {
    pub code: u16,
    pub jt: u8,
    pub jf: u8,
    pub k: u32,
}

#[repr(C)]
pub struct SockFprog {
    pub len: u16,
    pub filter: *const SockFilter,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct SeccompData {
    pub nr: i32,
    pub arch: u32,
    pub instruction_pointer: u64,
    pub args: [u64; 6],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct SeccompNotifSizes {
    pub seccomp_notif: u16,
    pub seccomp_notif_resp: u16,
    pub seccomp_data: u16,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct SeccompNotif {
    pub id: u64,
    pub pid: u32,
    pub flags: u32,
    pub data: SeccompData,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct SeccompNotifResp {
    pub id: u64,
    pub val: i64,
    pub error: i32,
    pub flags: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default)]
pub struct SeccompNotifAddfd {
    pub id: u64,
    pub flags: u32,
    pub srcfd: u32,
    pub newfd: u32,
    pub newfd_flags: u32,
}

// Linux ioctl request encoding (identical on x86_64 and aarch64)
const IOC_WRITE: u32 = 1;
const IOC_READ: u32 = 2;
const SECCOMP_IOC_MAGIC: u32 = b'!' as u32;

const fn ioc(dir: u32, ty: u32, nr: u32, size: usize) -> u32 {
    (dir << 30) | ((size as u32) << 16) | (ty << 8) | nr
}

const SECCOMP_IOCTL_NOTIF_RECV: u32 = ioc(
    IOC_READ | IOC_WRITE,
    SECCOMP_IOC_MAGIC,
    0,
    size_of::<SeccompNotif>(),
);
const SECCOMP_IOCTL_NOTIF_SEND: u32 = ioc(
    IOC_READ | IOC_WRITE,
    SECCOMP_IOC_MAGIC,
    1,
    size_of::<SeccompNotifResp>(),
);
const SECCOMP_IOCTL_NOTIF_ID_VALID: u32 =
    ioc(IOC_WRITE, SECCOMP_IOC_MAGIC, 2, size_of::<u64>());
const SECCOMP_IOCTL_NOTIF_ADDFD: u32 = ioc(
    IOC_WRITE,
    SECCOMP_IOC_MAGIC,
    3,
    size_of::<SeccompNotifAddfd>(),
);

fn bpf_stmt(code: u16, k: u32) -> SockFilter {
    SockFilter {
        code,
        jt: 0,
        jf: 0,
        k,
    }
}

fn bpf_jump(code: u16, k: u32, jt: u8, jf: u8) -> SockFilter {
    SockFilter { code, jt, jf, k }
}

/// Build a seccomp-BPF program that returns `SECCOMP_RET_USER_NOTIF` for every
/// syscall in `syscalls` on the current architecture, and `SECCOMP_RET_ALLOW` otherwise.
pub fn build_filter(syscalls: &[i64]) -> Vec<SockFilter> {
    build_filter_with_fastpath(&[], syscalls)
}

/// Build a seccomp-BPF program with a zero-trap fast-path for `*at()` syscalls in
/// `dirfd_at_syscalls`: if `args[0] == LAR_BYPASS_DIRFD` (already translated to a safe
/// absolute path in `liblar_exec_shim.so`), the BPF returns `SECCOMP_RET_ALLOW` directly
/// without waking the userspace supervisor.
pub fn build_filter_with_fastpath(
    dirfd_at_syscalls: &[i64],
    other_syscalls: &[i64],
) -> Vec<SockFilter> {
    let dirfd_len = dirfd_at_syscalls.len();
    let other_len = other_syscalls.len();
    let total_checks = dirfd_len + other_len;
    let mut prog = Vec::with_capacity(total_checks + 10);

    // [0..1] Check architecture; allow non-matching archs.
    prog.push(bpf_stmt(BPF_LD | BPF_W | BPF_ABS, OFFSET_ARCH));
    let skip_to_default_allow = (total_checks + 1) as u8;
    prog.push(bpf_jump(
        BPF_JMP | BPF_JEQ | BPF_K,
        AUDIT_ARCH_CURRENT,
        0,
        skip_to_default_allow,
    ));

    // [2] Load seccomp_data.nr.
    prog.push(bpf_stmt(BPF_LD | BPF_W | BPF_ABS, OFFSET_NR));

    // Tail layout starts at T = 3 + total_checks:
    //   T+0: RET ALLOW        (default fallthrough)
    //   T+1: LD arg0_lo       (bypass check entry for dirfd_at_syscalls)
    //   T+2: JEQ BYPASS_LO, jt=0, jf=3 -> T+6 (USER_NOTIF)
    //   T+3: LD arg0_hi
    //   T+4: JEQ 0xffffffff, jt=0, jf=1 -> T+6 (USER_NOTIF)
    //   T+5: RET ALLOW        (userspace-translated fast path)
    //   T+6: RET USER_NOTIF   (trap to supervisor)

    // [3 .. 3+dirfd_len] Match `*at()` syscalls -> jump to T+1 (bypass check).
    for (idx, &nr) in dirfd_at_syscalls.iter().enumerate() {
        let jt = ((dirfd_len - idx) + other_len) as u8;
        prog.push(bpf_jump(BPF_JMP | BPF_JEQ | BPF_K, nr as u32, jt, 0));
    }

    // [3+dirfd_len .. 3+total_checks] Match other intercepted syscalls -> jump to T+6 (USER_NOTIF).
    for (idx, &nr) in other_syscalls.iter().enumerate() {
        let jt = ((other_len - idx) + 5) as u8;
        prog.push(bpf_jump(BPF_JMP | BPF_JEQ | BPF_K, nr as u32, jt, 0));
    }

    // T+0: Default allow.
    prog.push(bpf_stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    // T+1..T+5: Fast-path check for args[0] == LAR_BYPASS_DIRFD (sign-extended -10001).
    prog.push(bpf_stmt(BPF_LD | BPF_W | BPF_ABS, OFFSET_ARG0_LO));
    prog.push(bpf_jump(
        BPF_JMP | BPF_JEQ | BPF_K,
        LAR_BYPASS_DIRFD_LO,
        0,
        3,
    ));
    prog.push(bpf_stmt(BPF_LD | BPF_W | BPF_ABS, OFFSET_ARG0_HI));
    prog.push(bpf_jump(
        BPF_JMP | BPF_JEQ | BPF_K,
        LAR_BYPASS_DIRFD_HI,
        0,
        1,
    ));
    prog.push(bpf_stmt(BPF_RET | BPF_K, SECCOMP_RET_ALLOW));
    // T+6: Notify userspace supervisor.
    prog.push(bpf_stmt(BPF_RET | BPF_K, SECCOMP_RET_USER_NOTIF));

    prog
}

/// Verify kernel `seccomp_unotify` ABI struct sizes match our definitions.
pub fn query_notif_sizes() -> io::Result<SeccompNotifSizes> {
    let mut sizes = SeccompNotifSizes::default();
    let res = unsafe {
        libc::syscall(
            libc::SYS_seccomp,
            SECCOMP_GET_NOTIF_SIZES,
            0usize,
            &mut sizes as *mut SeccompNotifSizes,
        )
    };
    if res < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(sizes)
}

/// Install a pre-built seccomp-BPF filter with `SECCOMP_FILTER_FLAG_NEW_LISTENER`
/// and return the listener file descriptor. Performs zero heap allocations so it is
/// safe to call right after `fork()` and before passing the listener fd to the parent.
pub fn install_prebuilt_unotify_filter(filter: &[SockFilter]) -> io::Result<OwnedFd> {
    let ret = unsafe { libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) };
    if ret != 0 {
        return Err(io::Error::last_os_error());
    }

    let fprog = SockFprog {
        len: filter.len() as u16,
        filter: filter.as_ptr(),
    };

    let fd = unsafe {
        libc::syscall(
            libc::SYS_seccomp,
            SECCOMP_SET_MODE_FILTER,
            SECCOMP_FILTER_FLAG_NEW_LISTENER,
            &fprog as *const SockFprog,
        )
    };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }

    // SAFETY: kernel just returned a freshly created listener fd owned by us.
    Ok(unsafe { OwnedFd::from_raw_fd(fd as RawFd) })
}

/// Install the seccomp-BPF filter with `SECCOMP_FILTER_FLAG_NEW_LISTENER` and
/// return the listener file descriptor.
pub fn install_unotify_filter(syscalls: &[i64]) -> io::Result<OwnedFd> {
    let filter = build_filter(syscalls);
    install_prebuilt_unotify_filter(&filter)
}

pub fn notif_recv(listener_fd: RawFd) -> io::Result<SeccompNotif> {
    let mut notif = SeccompNotif::default();
    let res = unsafe {
        libc::ioctl(
            listener_fd,
            SECCOMP_IOCTL_NOTIF_RECV as libc::Ioctl,
            &mut notif as *mut SeccompNotif,
        )
    };
    if res < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(notif)
}

pub fn notif_send(listener_fd: RawFd, resp: &SeccompNotifResp) -> io::Result<()> {
    let mut copy = *resp;
    let res = unsafe {
        libc::ioctl(
            listener_fd,
            SECCOMP_IOCTL_NOTIF_SEND as libc::Ioctl,
            &mut copy as *mut SeccompNotifResp,
        )
    };
    if res < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

pub fn notif_id_valid(listener_fd: RawFd, id: u64) -> bool {
    let mut id_copy = id;
    let res = unsafe {
        libc::ioctl(
            listener_fd,
            SECCOMP_IOCTL_NOTIF_ID_VALID as libc::Ioctl,
            &mut id_copy as *mut u64,
        )
    };
    res == 0
}

pub fn notif_addfd(
    listener_fd: RawFd,
    id: u64,
    srcfd: RawFd,
    newfd_flags: u32,
) -> io::Result<i32> {
    let addfd = SeccompNotifAddfd {
        id,
        flags: 0,
        srcfd: srcfd as u32,
        newfd: 0,
        newfd_flags,
    };
    let res = unsafe {
        libc::ioctl(
            listener_fd,
            SECCOMP_IOCTL_NOTIF_ADDFD as libc::Ioctl,
            &addfd as *const SeccompNotifAddfd,
        )
    };
    if res < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(res as i32)
}

/// Atomically install `srcfd` into the tracee and complete the syscall with that fd
/// in a single kernel ioctl (`SECCOMP_ADDFD_FLAG_SEND`, Linux 5.14+). Falls back to
/// `ADDFD` + `NOTIF_SEND` on older kernels.
pub fn notif_addfd_send(
    listener_fd: RawFd,
    id: u64,
    srcfd: RawFd,
    newfd_flags: u32,
) -> io::Result<i32> {
    let addfd = SeccompNotifAddfd {
        id,
        flags: SECCOMP_ADDFD_FLAG_SEND,
        srcfd: srcfd as u32,
        newfd: 0,
        newfd_flags,
    };
    let res = unsafe {
        libc::ioctl(
            listener_fd,
            SECCOMP_IOCTL_NOTIF_ADDFD as libc::Ioctl,
            &addfd as *const SeccompNotifAddfd,
        )
    };
    if res >= 0 {
        return Ok(res as i32);
    }
    let err = io::Error::last_os_error();
    if err.raw_os_error() == Some(libc::EINVAL) {
        let fd = notif_addfd(listener_fd, id, srcfd, newfd_flags)?;
        respond_value(listener_fd, id, fd as i64)?;
        return Ok(fd);
    }
    Err(err)
}

pub fn respond_errno(listener_fd: RawFd, id: u64, errno: i32) -> io::Result<()> {
    let resp = SeccompNotifResp {
        id,
        val: 0,
        error: -errno.abs(),
        flags: 0,
    };
    notif_send(listener_fd, &resp)
}

pub fn respond_value(listener_fd: RawFd, id: u64, val: i64) -> io::Result<()> {
    let resp = SeccompNotifResp {
        id,
        val,
        error: 0,
        flags: 0,
    };
    notif_send(listener_fd, &resp)
}

pub fn respond_continue(listener_fd: RawFd, id: u64) -> io::Result<()> {
    let resp = SeccompNotifResp {
        id,
        val: 0,
        error: 0,
        flags: SECCOMP_USER_NOTIF_FLAG_CONTINUE,
    };
    notif_send(listener_fd, &resp)
}

/// Send a single file descriptor over a Unix socket using `SCM_RIGHTS`.
/// Zero heap allocations (safe immediately after installing a seccomp_unotify filter).
pub fn send_fd(sock_fd: RawFd, fd_to_send: RawFd) -> io::Result<()> {
    #[repr(C, align(8))]
    struct AlignedCmsgBuf([u8; 64]);

    let mut byte = [0xA5u8; 1];
    let mut iov = libc::iovec {
        iov_base: byte.as_mut_ptr() as *mut libc::c_void,
        iov_len: 1,
    };

    let cmsg_space = unsafe { libc::CMSG_SPACE(size_of::<RawFd>() as u32) } as usize;
    let mut cmsg_buf = AlignedCmsgBuf([0u8; 64]);
    debug_assert!(cmsg_space <= cmsg_buf.0.len());

    let mut msg: libc::msghdr = unsafe { zeroed() };
    msg.msg_iov = &mut iov;
    msg.msg_iovlen = 1 as _;
    msg.msg_control = cmsg_buf.0.as_mut_ptr() as *mut libc::c_void;
    msg.msg_controllen = cmsg_space as _;

    unsafe {
        let cmsg = libc::CMSG_FIRSTHDR(&msg);
        (*cmsg).cmsg_level = libc::SOL_SOCKET;
        (*cmsg).cmsg_type = libc::SCM_RIGHTS;
        (*cmsg).cmsg_len = libc::CMSG_LEN(size_of::<RawFd>() as u32) as _;
        std::ptr::copy_nonoverlapping(
            &fd_to_send as *const RawFd as *const u8,
            libc::CMSG_DATA(cmsg),
            size_of::<RawFd>(),
        );
    }

    let n = unsafe {
        libc::syscall(
            libc::SYS_sendmsg,
            sock_fd,
            &msg as *const libc::msghdr,
            0 as libc::c_int,
        )
    };
    if n < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// Receive a single file descriptor over a Unix socket using `SCM_RIGHTS`.
pub fn recv_fd(sock_fd: RawFd) -> io::Result<OwnedFd> {
    let mut byte = [0u8; 1];
    let mut iov = libc::iovec {
        iov_base: byte.as_mut_ptr() as *mut libc::c_void,
        iov_len: 1,
    };

    let cmsg_space = unsafe { libc::CMSG_SPACE(size_of::<RawFd>() as u32) } as usize;
    let mut cmsg_buf = vec![0u8; cmsg_space];

    let mut msg: libc::msghdr = unsafe { zeroed() };
    msg.msg_iov = &mut iov;
    msg.msg_iovlen = 1 as _;
    msg.msg_control = cmsg_buf.as_mut_ptr() as *mut libc::c_void;
    msg.msg_controllen = cmsg_space as _;

    let n = unsafe { libc::recvmsg(sock_fd, &mut msg, libc::MSG_CMSG_CLOEXEC) };
    if n <= 0 {
        return Err(if n == 0 {
            io::Error::new(io::ErrorKind::UnexpectedEof, "child closed control socket")
        } else {
            io::Error::last_os_error()
        });
    }

    unsafe {
        let cmsg = libc::CMSG_FIRSTHDR(&msg);
        if cmsg.is_null()
            || (*cmsg).cmsg_level != libc::SOL_SOCKET
            || (*cmsg).cmsg_type != libc::SCM_RIGHTS
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "missing SCM_RIGHTS control message",
            ));
        }
        let mut fd: RawFd = -1;
        std::ptr::copy_nonoverlapping(
            libc::CMSG_DATA(cmsg),
            &mut fd as *mut RawFd as *mut u8,
            size_of::<RawFd>(),
        );
        if fd < 0 {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "invalid fd"));
        }
        Ok(OwnedFd::from_raw_fd(fd))
    }
}

pub fn create_socketpair() -> io::Result<(OwnedFd, OwnedFd)> {
    let mut fds = [-1 as RawFd; 2];
    let res = unsafe {
        libc::socketpair(
            libc::AF_UNIX,
            libc::SOCK_SEQPACKET | libc::SOCK_CLOEXEC,
            0,
            fds.as_mut_ptr(),
        )
    };
    if res != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(unsafe { (OwnedFd::from_raw_fd(fds[0]), OwnedFd::from_raw_fd(fds[1])) })
}

pub fn write_ack(fd: &OwnedFd) -> io::Result<()> {
    let b = [1u8; 1];
    let n = unsafe { libc::write(fd.as_raw_fd(), b.as_ptr() as *const libc::c_void, 1) };
    if n != 1 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

pub fn read_ack(fd: &OwnedFd) -> io::Result<()> {
    let mut b = [0u8; 1];
    let n = unsafe { libc::read(fd.as_raw_fd(), b.as_mut_ptr() as *mut libc::c_void, 1) };
    if n != 1 {
        return Err(if n == 0 {
            io::Error::new(io::ErrorKind::UnexpectedEof, "peer closed before ack")
        } else {
            io::Error::last_os_error()
        });
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bpf_filter_jumps_land_on_expected_returns() {
        let syscalls = [libc::SYS_openat, libc::SYS_execve];
        let prog = build_filter(&syscalls);
        let tail = prog.len() - 7;
        let default_allow_idx = tail;
        let bypass_allow_idx = tail + 5;
        let notif_idx = tail + 6;

        assert_eq!(prog[default_allow_idx].k, SECCOMP_RET_ALLOW);
        assert_eq!(prog[bypass_allow_idx].k, SECCOMP_RET_ALLOW);
        assert_eq!(prog[notif_idx].k, SECCOMP_RET_USER_NOTIF);

        // Instruction 1 is arch JEQ: mismatch (jf) must jump directly to default RET ALLOW (T+0).
        let arch_jmp = prog[1];
        assert_eq!(2 + arch_jmp.jf as usize, default_allow_idx);

        // build_filter puts all syscalls in other_syscalls -> jump directly to RET USER_NOTIF (T+6).
        for (i, &nr) in syscalls.iter().enumerate() {
            let pc = 3 + i;
            let insn = prog[pc];
            assert_eq!(insn.k, nr as u32);
            assert_eq!(pc + 1 + insn.jt as usize, notif_idx);
        }

        // build_filter_with_fastpath routes dirfd `*at()` syscalls to bypass check (T+1)
        // and other syscalls directly to RET USER_NOTIF (T+6).
        let fp = build_filter_with_fastpath(&[libc::SYS_openat], &[libc::SYS_execve]);
        let fp_tail = fp.len() - 7;
        let fp_bypass_entry = fp_tail + 1;
        let fp_notif = fp_tail + 6;
        assert_eq!(2 + fp[1].jf as usize, fp_tail);
        assert_eq!(fp[3].k, libc::SYS_openat as u32);
        assert_eq!(3 + 1 + fp[3].jt as usize, fp_bypass_entry);
        assert_eq!(fp[4].k, libc::SYS_execve as u32);
        assert_eq!(4 + 1 + fp[4].jt as usize, fp_notif);
        assert_eq!((fp_tail + 2) + 1 + fp[fp_tail + 2].jf as usize, fp_notif);
        assert_eq!((fp_tail + 4) + 1 + fp[fp_tail + 4].jf as usize, fp_notif);
    }
}
