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
    if command.is_empty() {
        return Err(io::Error::new(io::ErrorKind::InvalidInput, "empty command"));
    }

    let orig_argv0 = command[0].clone();
    let guest_prog = resolve_program_in_path(vfs, cwd, &command[0])?;
    prepare_launch_recursive(vfs, &guest_prog, &orig_argv0, &command[1..], 0)
}

fn prepare_launch_recursive(
    vfs: &Vfs,
    guest_prog: &str,
    argv0: &str,
    extra_args: &[String],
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
        return prepare_launch_recursive(vfs, &interp, &interp, &new_args, depth + 1);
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

        let lib_path = build_guest_library_path(vfs);
        let mut argv = Vec::with_capacity(extra_args.len() + 6);
        argv.push(interp_translated.host_path.to_string_lossy().into_owned());
        argv.push("--argv0".to_string());
        argv.push(argv0.to_string());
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
    let candidates = [
        "lib",
        "usr/lib",
        "lib64",
        "usr/lib64",
        "lib/aarch64-linux-gnu",
        "usr/lib/aarch64-linux-gnu",
        "lib/x86_64-linux-gnu",
        "usr/lib/x86_64-linux-gnu",
    ];
    let mut dirs = Vec::new();
    for rel in candidates {
        let p = vfs.rootfs().join(rel);
        if p.is_dir() {
            dirs.push(p.to_string_lossy().into_owned());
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
