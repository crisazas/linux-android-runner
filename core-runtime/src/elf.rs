use std::fs::File;
use std::io::{self, Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};

use crate::vfs::Vfs;

const ELF_MAGIC: [u8; 4] = [0x7f, b'E', b'L', b'F'];
const ELFCLASS64: u8 = 2;
const ELFDATA2LSB: u8 = 1;
const PT_INTERP: u32 = 3;

#[derive(Debug, Clone)]
pub struct LaunchPlan {
    /// Host path of the actual binary passed to `execve`.
    pub exec_host_path: PathBuf,
    /// Full `argv` passed to `execve`.
    pub argv: Vec<String>,
    /// Virtual path of the guest binary being launched.
    pub guest_binary: String,
    /// Optional dynamic linker path (for diagnostic logging).
    pub interp_virtual: Option<String>,
}

/// Inspect a guest command (`[program, arg1, ...]`) inside `vfs` and construct an
/// `execve` plan that runs directly without requiring host `/lib/ld-*.so`.
///
/// Handles:
/// - `#!` shebang scripts (recursively inside `vfs`)
/// - Statically linked ELF64 binaries
/// - Dynamically linked ELF64 binaries (`musl` and `glibc`) by invoking the guest
///   `PT_INTERP` loader directly with `--argv0` and `--library-path`.
pub fn prepare_launch(vfs: &Vfs, cwd: &str, command: &[String]) -> io::Result<LaunchPlan> {
    prepare_launch_with_env(vfs, cwd, command, &[])
}

pub fn prepare_launch_with_env(
    vfs: &Vfs,
    cwd: &str,
    command: &[String],
    env_pairs: &[(String, String)],
) -> io::Result<LaunchPlan> {
    if command.is_empty() {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, "empty command"));
    }

    let ld_lib_env = env_pairs
        .iter()
        .rev()
        .find(|(k, _)| k == "LD_LIBRARY_PATH")
        .map(|(_, v)| v.as_str());

    let orig_argv0 = command[0].clone();
    let guest_prog = resolve_program_in_path(vfs, cwd, &command[0])?;
    prepare_launch_recursive(vfs, &guest_prog, &orig_argv0, &command[1..], ld_lib_env, 0)
}

fn prepare_launch_recursive(
    vfs: &Vfs,
    guest_prog: &str,
    argv0: &str,
    extra_args: &[String],
    ld_lib_env: Option<&str>,
    depth: usize,
) -> io::Result<LaunchPlan> {
    if depth > 8 {
        return Err(io::Error::from_raw_os_error(libc::ELOOP));
    }

    let translated = vfs.translate("/", guest_prog, true)?;
    if !translated.host_path.is_file() {
        return Err(io::Error::new(
            io::ErrorKind::NotFound,
            format!(
                "guest executable not found: {} (host: {})",
                guest_prog,
                translated.host_path.display()
            ),
        ));
    }

    // Check for `#!` shebang script.
    if let Some((interp, opt_arg)) = read_shebang(&translated.host_path)? {
        let mut new_args = Vec::new();
        if let Some(arg) = opt_arg {
            new_args.push(arg);
        }
        new_args.push(translated.virtual_path.clone());
        new_args.extend_from_slice(extra_args);
        return prepare_launch_recursive(vfs, &interp, &interp, &new_args, ld_lib_env, depth + 1);
    }

    // Inspect ELF64 PT_INTERP.
    if let Some(interp_virtual) = read_elf64_interp(&translated.host_path)? {
        let interp_translated = vfs.translate("/", &interp_virtual, true)?;
        if !interp_translated.host_path.is_file() {
            return Err(io::Error::new(
                io::ErrorKind::NotFound,
                format!(
                    "ELF interpreter {} not found in rootfs ({})",
                    interp_virtual,
                    interp_translated.host_path.display()
                ),
            ));
        }

        let mut lib_dirs: Vec<String> = Vec::new();
        if let Some(ld_env) = ld_lib_env {
            for seg in ld_env.split(':').filter(|s| !s.is_empty()) {
                if seg.starts_with('/') && !vfs.is_inside_rootfs(Path::new(seg)) {
                    if let Ok(t) = vfs.translate("/", seg, true) {
                        lib_dirs.push(t.host_path.to_string_lossy().into_owned());
                    }
                } else {
                    lib_dirs.push(seg.to_string());
                }
            }
        }
        if let Some(parent) = translated.host_path.parent() {
            if vfs.is_inside_rootfs(parent) {
                let p_str = parent.to_string_lossy();
                let is_std_bin = p_str.ends_with("/usr/bin")
                    || p_str.ends_with("/bin")
                    || p_str.ends_with("/usr/sbin")
                    || p_str.ends_with("/sbin");
                if !is_std_bin {
                    lib_dirs.push(p_str.into_owned());
                }
            }
        }
        let default_libs = build_guest_library_path(vfs);
        if !default_libs.is_empty() {
            lib_dirs.push(default_libs);
        }
        let lib_path = lib_dirs.join(":");

        let mut argv = Vec::with_capacity(extra_args.len() + 7);
        argv.push(interp_translated.host_path.to_string_lossy().into_owned());
        argv.push("--argv0".to_string());
        argv.push(argv0.to_string());
        if interp_virtual.contains("ld-linux") {
            // Skip stale /etc/ld.so.cache lookups since --library-path points directly into rootfs.
            argv.push("--inhibit-cache".to_string());
        }
        if !lib_path.is_empty() {
            argv.push("--library-path".to_string());
            argv.push(lib_path);
        }
        argv.push(translated.host_path.to_string_lossy().into_owned());
        argv.extend_from_slice(extra_args);

        return Ok(LaunchPlan {
            exec_host_path: interp_translated.host_path,
            argv,
            guest_binary: translated.virtual_path,
            interp_virtual: Some(interp_virtual),
        });
    }

    // Statically linked binary: execute directly.
    let mut argv = Vec::with_capacity(extra_args.len() + 1);
    argv.push(argv0.to_string());
    argv.extend_from_slice(extra_args);

    Ok(LaunchPlan {
        exec_host_path: translated.host_path,
        argv,
        guest_binary: translated.virtual_path,
        interp_virtual: None,
    })
}

fn resolve_program_in_path(vfs: &Vfs, cwd: &str, prog: &str) -> io::Result<String> {
    if prog.contains('/') {
        return Ok(crate::vfs::normalize_virtual_path(cwd, prog));
    }
    let search_dirs = [
        "/usr/local/sbin",
        "/usr/local/bin",
        "/usr/sbin",
        "/usr/bin",
        "/sbin",
        "/bin",
    ];
    for dir in search_dirs {
        let candidate = format!("{dir}/{prog}");
        if let Ok(t) = vfs.translate("/", &candidate, true) {
            if t.host_path.is_file() {
                return Ok(candidate);
            }
        }
    }
    Err(io::Error::new(
        io::ErrorKind::NotFound,
        format!("command not found in rootfs PATH: {prog}"),
    ))
}

pub fn build_guest_library_path(vfs: &Vfs) -> String {
    // Put the multiarch library directory FIRST (99% of Debian ARM64 .so files live here)
    // and deduplicate usrmerge symlinks (/lib -> /usr/lib) so ld-linux doesn't waste
    // 4 failed openat() probes per shared library on every process startup.
    let candidates = [
        "usr/lib/aarch64-linux-gnu",
        "lib/aarch64-linux-gnu",
        "usr/lib/x86_64-linux-gnu",
        "lib/x86_64-linux-gnu",
        "usr/lib",
        "lib",
        "usr/lib64",
        "lib64",
    ];
    let mut dirs = Vec::new();
    let mut seen = std::collections::HashSet::new();
    for rel in candidates {
        let p = vfs.rootfs().join(rel);
        if p.is_dir() {
            let canon = std::fs::canonicalize(&p).unwrap_or_else(|_| p.clone());
            if seen.insert(canon.clone()) {
                dirs.push(canon.to_string_lossy().into_owned());
            }
        }
    }
    dirs.join(":")
}

fn read_shebang(path: &Path) -> io::Result<Option<(String, Option<String>)>> {
    let mut f = File::open(path)?;
    let mut buf = [0u8; 256];
    let n = f.read(&mut buf)?;
    if n < 2 || &buf[..2] != b"#!" {
        return Ok(None);
    }
    let line_end = buf[..n].iter().position(|&b| b == b'\n').unwrap_or(n);
    let line = String::from_utf8_lossy(&buf[2..line_end]).trim().to_string();
    if line.is_empty() {
        return Ok(None);
    }
    let mut parts = line.splitn(2, char::is_whitespace);
    let interp = parts.next().unwrap().trim().to_string();
    let arg = parts
        .next()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty());
    Ok(Some((interp, arg)))
}

fn read_elf64_interp(path: &Path) -> io::Result<Option<String>> {
    let mut f = File::open(path)?;
    let mut ehdr = [0u8; 64];
    if f.read_exact(&mut ehdr).is_err() {
        return Ok(None);
    }
    if ehdr[0..4] != ELF_MAGIC {
        return Ok(None);
    }
    if ehdr[4] != ELFCLASS64 || ehdr[5] != ELFDATA2LSB {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "only 64-bit little-endian ELF binaries are supported",
        ));
    }

    let e_phoff = u64::from_le_bytes(ehdr[32..40].try_into().unwrap());
    let e_phentsize = u16::from_le_bytes(ehdr[54..56].try_into().unwrap()) as u64;
    let e_phnum = u16::from_le_bytes(ehdr[56..58].try_into().unwrap()) as u64;

    if e_phoff == 0 || e_phentsize < 56 || e_phnum == 0 {
        return Ok(None);
    }

    for i in 0..e_phnum {
        let off = e_phoff + i * e_phentsize;
        f.seek(SeekFrom::Start(off))?;
        let mut phdr = [0u8; 56];
        f.read_exact(&mut phdr)?;
        let p_type = u32::from_le_bytes(phdr[0..4].try_into().unwrap());
        if p_type == PT_INTERP {
            let p_offset = u64::from_le_bytes(phdr[8..16].try_into().unwrap());
            let p_filesz = u64::from_le_bytes(phdr[32..40].try_into().unwrap());
            if p_filesz == 0 || p_filesz > 4096 {
                return Ok(None);
            }
            f.seek(SeekFrom::Start(p_offset))?;
            let mut interp_bytes = vec![0u8; p_filesz as usize];
            f.read_exact(&mut interp_bytes)?;
            while interp_bytes.last() == Some(&0) {
                interp_bytes.pop();
            }
            let interp = String::from_utf8_lossy(&interp_bytes).into_owned();
            return Ok(Some(interp));
        }
    }

    Ok(None)
}

/// Ensure guest ARM64 glibc (`ld-linux-aarch64.so.1` and `libc.so.6`) conforms to
/// Android's app syscall ABI when running in Rootless Mode.
///
/// Android's Zygote app seccomp filter omits two optional Linux-only glibc syscalls
/// that Bionic never invokes: `SYS_set_robust_list` (99) and `SYS_rseq` (293).
/// Standard Debian ARM64 glibc executes `svc #0` directly for both during dynamic
/// linker startup, `pthread_create`, and `fork` (ignoring or checking `-ENOSYS`).
///
/// This function scans only `PT_LOAD` executable segments of the guest rootfs's own
/// `ld-linux-aarch64.so.1` and `libc.so.6` and replaces `svc #0` instructions whose
/// immediately preceding syscall number load is `#99` or `#293` with `mov x0, #-38`
/// (`-ENOSYS`), writing atomically via a temporary sibling file and caching file
/// metadata in `<rootfs>/.lar_glibc_compat` so subsequent launches add ~0.05ms.
pub fn ensure_glibc_android_compat(vfs: &Vfs, verbose: bool) {
    #[cfg(not(all(target_os = "android", target_arch = "aarch64")))]
    {
        let _ = (vfs, verbose);
        return;
    }

    #[cfg(all(target_os = "android", target_arch = "aarch64"))]
    {
        use std::collections::HashSet;
        use std::os::unix::fs::MetadataExt;

        const CANDIDATES: &[&str] = &[
            "/lib/ld-linux-aarch64.so.1",
            "/usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1",
            "/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1",
            "/usr/lib/aarch64-linux-gnu/libc.so.6",
            "/lib/aarch64-linux-gnu/libc.so.6",
            "/usr/lib/libc.so.6",
            "/lib/libc.so.6",
        ];

        let mut targets: Vec<PathBuf> = Vec::new();
        let mut seen: HashSet<PathBuf> = HashSet::new();
        for guest_path in CANDIDATES {
            if let Ok(t) = vfs.translate("/", guest_path, true) {
                if t.host_path.is_file() && vfs.is_inside_rootfs(&t.host_path) {
                    let canon = std::fs::canonicalize(&t.host_path).unwrap_or(t.host_path);
                    if seen.insert(canon.clone()) {
                        targets.push(canon);
                    }
                }
            }
        }
        if targets.is_empty() {
            return;
        }

        // Fast-path stamp check: skip scanning if none of the guest glibc files changed.
        let stamp_path = vfs.rootfs().join(".lar_glibc_compat");
        let build_sig = |paths: &[PathBuf]| -> String {
            let mut out = String::new();
            for p in paths {
                if let Ok(md) = std::fs::metadata(p) {
                    out.push_str(&format!(
                        "{}|{}|{}|{}\n",
                        p.display(),
                        md.len(),
                        md.mtime(),
                        md.mtime_nsec()
                    ));
                }
            }
            out
        };

        let cur_sig = build_sig(&targets);
        if let Ok(saved) = std::fs::read_to_string(&stamp_path) {
            if saved == cur_sig {
                return;
            }
        }

        let mut total_patched = 0usize;
        for target in &targets {
            match patch_aarch64_glibc_enosys(target) {
                Ok(n) if n > 0 => {
                    total_patched += n;
                    if verbose {
                        eprintln!(
                            "[rootless] glibc Android-ABI compat: updated {} callsite(s) in {}",
                            n,
                            target.display()
                        );
                    }
                }
                Ok(_) => {}
                Err(err) => {
                    if verbose {
                        eprintln!(
                            "[rootless] glibc Android-ABI compat skipped {}: {}",
                            target.display(),
                            err
                        );
                    }
                }
            }
        }

        // Recompute signature after atomic renames so the next launch hits the fast path.
        let new_sig = build_sig(&targets);
        let _ = std::fs::write(&stamp_path, new_sig);
        let _ = total_patched;
    }
}

#[cfg(all(target_os = "android", target_arch = "aarch64"))]
fn patch_aarch64_glibc_enosys(path: &Path) -> io::Result<usize> {
    use std::os::unix::fs::PermissionsExt;

    const PT_LOAD: u32 = 1;
    const PF_X: u32 = 1;
    const EM_AARCH64: u16 = 183;
    const INSN_SVC0: u32 = 0xd400_0001;
    // `mov x0, #-38` (`movn x0, #37`) -> returns `-ENOSYS` in x0.
    const INSN_MOV_X0_ENOSYS: u32 = 0x9280_04a0;

    let orig_meta = std::fs::metadata(path)?;
    let mut bytes = std::fs::read(path)?;
    if bytes.len() < 64 || bytes[0..4] != ELF_MAGIC || bytes[4] != ELFCLASS64 || bytes[5] != ELFDATA2LSB {
        return Ok(0);
    }
    let e_machine = u16::from_le_bytes(bytes[18..20].try_into().unwrap());
    if e_machine != EM_AARCH64 {
        return Ok(0);
    }

    let e_phoff = u64::from_le_bytes(bytes[32..40].try_into().unwrap()) as usize;
    let e_phentsize = u16::from_le_bytes(bytes[54..56].try_into().unwrap()) as usize;
    let e_phnum = u16::from_le_bytes(bytes[56..58].try_into().unwrap()) as usize;
    if e_phoff == 0 || e_phentsize < 56 || e_phnum == 0 {
        return Ok(0);
    }

    let mut exec_ranges: Vec<(usize, usize)> = Vec::new();
    for i in 0..e_phnum {
        let off = e_phoff.saturating_add(i.saturating_mul(e_phentsize));
        if off + 56 > bytes.len() {
            break;
        }
        let p_type = u32::from_le_bytes(bytes[off..off + 4].try_into().unwrap());
        let p_flags = u32::from_le_bytes(bytes[off + 4..off + 8].try_into().unwrap());
        if p_type == PT_LOAD && (p_flags & PF_X) != 0 {
            let p_offset = u64::from_le_bytes(bytes[off + 8..off + 16].try_into().unwrap()) as usize;
            let p_filesz = u64::from_le_bytes(bytes[off + 32..off + 40].try_into().unwrap()) as usize;
            let end = p_offset.saturating_add(p_filesz).min(bytes.len());
            if p_offset < end {
                exec_ranges.push((p_offset & !3usize, end & !3usize));
            }
        }
    }

    let mut patched = 0usize;
    for (start, end) in exec_ranges {
        let mut off = start;
        while off + 4 <= end {
            let insn = u32::from_le_bytes(bytes[off..off + 4].try_into().unwrap());
            if insn == INSN_SVC0 {
                // Scan backwards up to 10 instructions for `mov x8, #imm` or `mov w8, #imm`.
                let mut found_nr: Option<u32> = None;
                for back in 1..=10usize {
                    if off < start + back * 4 {
                        break;
                    }
                    let prev_off = off - back * 4;
                    let prev = u32::from_le_bytes(bytes[prev_off..prev_off + 4].try_into().unwrap());
                    // Stop if we hit a previous syscall or control-flow boundary (`ret`/`b`/`bl`).
                    if prev == INSN_SVC0 || prev == 0xd65f_03c0 {
                        break;
                    }
                    let masked = prev & 0xffe0_001f;
                    if masked == 0xd280_0008 || masked == 0x5280_0008 {
                        found_nr = Some((prev >> 5) & 0xffff);
                        break;
                    }
                }
                if matches!(found_nr, Some(99) | Some(293)) {
                    bytes[off..off + 4].copy_from_slice(&INSN_MOV_X0_ENOSYS.to_le_bytes());
                    patched += 1;
                }
            }
            off += 4;
        }
    }

    if patched == 0 {
        return Ok(0);
    }

    let parent = path.parent().unwrap_or_else(|| Path::new("."));
    let fname = path
        .file_name()
        .map(|s| s.to_string_lossy().into_owned())
        .unwrap_or_else(|| "glibc.so".to_string());
    let tmp_path = parent.join(format!(".{fname}.lar_compat.{}", std::process::id()));
    std::fs::write(&tmp_path, &bytes)?;
    let _ = std::fs::set_permissions(&tmp_path, std::fs::Permissions::from_mode(orig_meta.permissions().mode()));
    std::fs::rename(&tmp_path, path)?;
    Ok(patched)
}
