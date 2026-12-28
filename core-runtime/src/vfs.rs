use std::collections::{HashMap, HashSet};
use std::fs;
use std::io;
use std::path::{Path, PathBuf};
use std::sync::RwLock;

use crate::BindMount;

const MAX_SYMLINK_DEPTH: usize = 40;
const MAX_SYMLINK_CACHE: usize = 4096;
const MAX_MISSING_DIR_CACHE: usize = 512;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DirectOpenProbe {
    RegularOrRelSymlink,
    AbsSymlink,
    NotFound,
}

#[derive(Debug)]
pub struct Vfs {
    rootfs: PathBuf,
    binds: Vec<BindMount>,
    bind_prefixes: Vec<String>,
    /// Cache of host path -> Some(symlink_target) or None (not a symlink).
    /// Eliminates redundant per-component lstat() calls across hot paths (ld-linux, Firefox, dpkg).
    symlink_cache: RwLock<HashMap<PathBuf, Option<PathBuf>>>,
    /// Full normalized virtual path -> TranslatedPath cache for O(1) repeated lookups.
    path_cache: RwLock<HashMap<(bool, String), TranslatedPath>>,
    /// Cache of known-missing loader probe directories (e.g. `glibc-hwcaps`, `tls`) so
    /// repeated dynamic-linker `.so` probes return ENOENT in O(1) without kernel lstat().
    missing_probe_dirs: RwLock<HashSet<PathBuf>>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TranslatedPath {
    pub virtual_path: String,
    pub host_path: PathBuf,
    pub is_passthrough: bool,
    pub read_only: bool,
}

impl Vfs {
    pub fn new(rootfs: &Path, mut binds: Vec<BindMount>) -> io::Result<Self> {
        let canonical_rootfs = fs::canonicalize(rootfs)?;
        for bind in &mut binds {
            bind.guest = normalize_virtual_path("/", &bind.guest);
            if let Ok(canon) = fs::canonicalize(&bind.host) {
                bind.host = canon;
            }
        }
        // Longest guest prefix first for deterministic mount precedence.
        binds.sort_by(|a, b| b.guest.len().cmp(&a.guest.len()));
        let bind_prefixes = binds
            .iter()
            .map(|b| {
                if b.guest == "/" {
                    "/".to_string()
                } else {
                    format!("{}/", b.guest)
                }
            })
            .collect();
        Ok(Self {
            rootfs: canonical_rootfs,
            binds,
            bind_prefixes,
            symlink_cache: RwLock::new(HashMap::with_capacity(512)),
            path_cache: RwLock::new(HashMap::with_capacity(512)),
            missing_probe_dirs: RwLock::new(HashSet::with_capacity(64)),
        })
    }

    pub fn invalidate_cache(&self) {
        if let Ok(mut cache) = self.symlink_cache.write() {
            cache.clear();
        }
        if let Ok(mut pcache) = self.path_cache.write() {
            pcache.clear();
        }
        if let Ok(mut mcache) = self.missing_probe_dirs.write() {
            mcache.clear();
        }
    }

    pub fn lookup_symlink_target(&self, host_path: &Path) -> Option<PathBuf> {
        self.lookup_symlink(host_path)
    }

    /// Fast probe for direct in-rootfs `openat` calls (e.g. `ld-linux` loading `.so` files):
    /// avoids a redundant kernel path walk on `ENOENT` and caches missing `glibc-hwcaps`/`tls`
    /// loader probe directories in RAM.
    pub fn probe_direct_open(&self, host_path: &Path) -> DirectOpenProbe {
        if let Ok(cache) = self.symlink_cache.read() {
            if let Some(entry) = cache.get(host_path) {
                return if entry.as_ref().map(|t| t.is_absolute()).unwrap_or(false) {
                    DirectOpenProbe::AbsSymlink
                } else {
                    DirectOpenProbe::RegularOrRelSymlink
                };
            }
        }
        if let Some(parent) = host_path.parent() {
            if let Ok(mcache) = self.missing_probe_dirs.read() {
                if mcache.contains(parent) {
                    return DirectOpenProbe::NotFound;
                }
            }
        }
        match fs::symlink_metadata(host_path) {
            Ok(meta) => {
                let target = if meta.file_type().is_symlink() {
                    fs::read_link(host_path).ok()
                } else {
                    None
                };
                let is_abs = target.as_ref().map(|t| t.is_absolute()).unwrap_or(false);
                if let Ok(mut cache) = self.symlink_cache.write() {
                    if cache.len() >= MAX_SYMLINK_CACHE {
                        cache.clear();
                    }
                    cache.insert(host_path.to_path_buf(), target);
                }
                if is_abs {
                    DirectOpenProbe::AbsSymlink
                } else {
                    DirectOpenProbe::RegularOrRelSymlink
                }
            }
            Err(e) if e.kind() == io::ErrorKind::NotFound => {
                if let Some(parent) = host_path.parent() {
                    let ps = parent.to_string_lossy();
                    if (ps.contains("/glibc-hwcaps") || ps.contains("/tls/"))
                        && fs::symlink_metadata(parent).is_err()
                    {
                        if let Ok(mut mcache) = self.missing_probe_dirs.write() {
                            if mcache.len() >= MAX_MISSING_DIR_CACHE {
                                mcache.clear();
                            }
                            mcache.insert(parent.to_path_buf());
                        }
                    }
                }
                DirectOpenProbe::NotFound
            }
            Err(_) => DirectOpenProbe::RegularOrRelSymlink,
        }
    }

    fn lookup_symlink(&self, host_path: &Path) -> Option<PathBuf> {
        if let Ok(cache) = self.symlink_cache.read() {
            if let Some(entry) = cache.get(host_path) {
                return entry.clone();
            }
        }
        let resolved = match fs::symlink_metadata(host_path) {
            Ok(meta) if meta.file_type().is_symlink() => fs::read_link(host_path).ok(),
            Ok(_) => None,
            // Don't cache negative lookups (files may be created right after).
            Err(_) => return None,
        };
        if let Ok(mut cache) = self.symlink_cache.write() {
            if cache.len() >= MAX_SYMLINK_CACHE {
                cache.clear();
            }
            cache.insert(host_path.to_path_buf(), resolved.clone());
        }
        resolved
    }

    pub fn rootfs(&self) -> &Path {
        &self.rootfs
    }

    pub fn binds(&self) -> &[BindMount] {
        &self.binds
    }

    /// Translate a guest path (relative to `base_cwd` or absolute) to a host path,
    /// resolving symlinks inside the virtualized rootfs so absolute symlinks
    /// (e.g. `/bin/sh -> /bin/busybox`) never escape onto the host.
    pub fn translate(
        &self,
        base_cwd: &str,
        guest_path: &str,
        follow_last_symlink: bool,
    ) -> io::Result<TranslatedPath> {
        if guest_path.is_empty() {
            return Err(io::Error::from_raw_os_error(libc::ENOENT));
        }
        let initial = normalize_virtual_path(base_cwd, guest_path);
        if let Ok(pcache) = self.path_cache.read() {
            if let Some(hit) = pcache.get(&(follow_last_symlink, initial.clone())) {
                return Ok(hit.clone());
            }
        }
        let res = self.resolve_virtual(&initial, follow_last_symlink, 0)?;
        if let Ok(mut pcache) = self.path_cache.write() {
            if pcache.len() >= MAX_SYMLINK_CACHE {
                pcache.clear();
            }
            pcache.insert((follow_last_symlink, initial), res.clone());
        }
        Ok(res)
    }

    fn resolve_virtual(
        &self,
        vpath: &str,
        follow_last_symlink: bool,
        depth: usize,
    ) -> io::Result<TranslatedPath> {
        if depth > MAX_SYMLINK_DEPTH {
            return Err(io::Error::from_raw_os_error(libc::ELOOP));
        }

        // Check bind mounts first.
        if let Some(mapped) = self.match_bind(vpath) {
            return Ok(mapped);
        }

        // Check host passthrough mounts (/proc, /sys, standard /dev nodes).
        if is_passthrough_path(vpath) {
            return Ok(TranslatedPath {
                virtual_path: vpath.to_string(),
                host_path: PathBuf::from(vpath),
                is_passthrough: true,
                read_only: false,
            });
        }

        let parts: Vec<&str> = vpath.split('/').filter(|p| !p.is_empty()).collect();
        let mut current_vpath = String::from("/");
        let mut current_host = self.rootfs.clone();

        for (idx, part) in parts.iter().enumerate() {
            let is_last = idx + 1 == parts.len();
            if current_vpath != "/" {
                current_vpath.push('/');
            }
            current_vpath.push_str(part);
            current_host.push(part);

            // Re-check bind mount / passthrough after appending a component.
            if let Some(mapped) = self.match_bind(&current_vpath) {
                if is_last {
                    return Ok(mapped);
                }
                let mut rest = mapped.virtual_path;
                for rem in &parts[idx + 1..] {
                    if rest != "/" {
                        rest.push('/');
                    }
                    rest.push_str(rem);
                }
                if let Some(full_mapped) = self.match_bind(&rest) {
                    return Ok(full_mapped);
                }
            }

            if is_passthrough_path(&current_vpath) {
                let mut full_vpath = current_vpath;
                for rem in &parts[idx + 1..] {
                    full_vpath.push('/');
                    full_vpath.push_str(rem);
                }
                return Ok(TranslatedPath {
                    host_path: PathBuf::from(&full_vpath),
                    virtual_path: full_vpath,
                    is_passthrough: true,
                    read_only: false,
                });
            }

            // Inspect whether this component is a symlink inside rootfs (cached).
            if !is_last || follow_last_symlink {
                if let Some(target) = self.lookup_symlink(&current_host) {
                    let target_str = target.to_string_lossy();
                    let parent_vpath = parent_virtual_dir(&current_vpath);
                    let mut next_vpath = normalize_virtual_path(&parent_vpath, &target_str);
                    if !is_last {
                        for rem in &parts[idx + 1..] {
                            if next_vpath != "/" {
                                next_vpath.push('/');
                            }
                            next_vpath.push_str(rem);
                        }
                    }
                    return self.resolve_virtual(&next_vpath, follow_last_symlink, depth + 1);
                }
            }
        }

        Ok(TranslatedPath {
            virtual_path: current_vpath,
            host_path: current_host,
            is_passthrough: false,
            read_only: false,
        })
    }

    fn match_bind(&self, vpath: &str) -> Option<TranslatedPath> {
        for (bind, prefix) in self.binds.iter().zip(self.bind_prefixes.iter()) {
            if vpath == bind.guest {
                return Some(TranslatedPath {
                    virtual_path: vpath.to_string(),
                    host_path: bind.host.clone(),
                    is_passthrough: false,
                    read_only: bind.read_only,
                });
            }
            if let Some(rest) = vpath.strip_prefix(prefix.as_str()) {
                return Some(TranslatedPath {
                    virtual_path: vpath.to_string(),
                    host_path: bind.host.join(rest),
                    is_passthrough: false,
                    read_only: bind.read_only,
                });
            }
        }
        None
    }

    /// Map a host path back into a virtual guest path if it lies inside rootfs or a bind mount.
    pub fn host_to_virtual(&self, host_path: &Path) -> Option<String> {
        for bind in &self.binds {
            if let Ok(rel) = host_path.strip_prefix(&bind.host) {
                let rel_str = rel.to_string_lossy();
                if rel_str.is_empty() {
                    return Some(bind.guest.clone());
                }
                return Some(normalize_virtual_path(&bind.guest, &rel_str));
            }
        }
        if let Ok(rel) = host_path.strip_prefix(&self.rootfs) {
            let rel_str = rel.to_string_lossy();
            if rel_str.is_empty() {
                return Some("/".to_string());
            }
            return Some(format!("/{}", rel_str));
        }
        None
    }

    pub fn is_inside_rootfs(&self, host_path: &Path) -> bool {
        host_path.starts_with(&self.rootfs)
            || self.binds.iter().any(|b| host_path.starts_with(&b.host))
    }
}

pub fn normalize_virtual_path(base_cwd: &str, raw: &str) -> String {
    let mut stack: Vec<&str> = Vec::new();
    let combined = if raw.starts_with('/') {
        raw.to_string()
    } else if base_cwd.ends_with('/') {
        format!("{base_cwd}{raw}")
    } else {
        format!("{base_cwd}/{raw}")
    };

    for comp in combined.split('/') {
        match comp {
            "" | "." => {}
            ".." => {
                stack.pop();
            }
            other => stack.push(other),
        }
    }

    if stack.is_empty() {
        "/".to_string()
    } else {
        format!("/{}", stack.join("/"))
    }
}

fn parent_virtual_dir(vpath: &str) -> String {
    if vpath == "/" {
        return "/".to_string();
    }
    match vpath.rfind('/') {
        Some(0) | None => "/".to_string(),
        Some(pos) => vpath[..pos].to_string(),
    }
}

pub fn is_passthrough_path(vpath: &str) -> bool {
    matches!(
        vpath,
        "/proc"
            | "/sys"
            | "/dev/null"
            | "/dev/zero"
            | "/dev/full"
            | "/dev/random"
            | "/dev/urandom"
            | "/dev/tty"
            | "/dev/ptmx"
            | "/dev/pts"
            | "/dev/stdin"
            | "/dev/stdout"
            | "/dev/stderr"
            | "/dev/kgsl-3d0"
            | "/dev/ashmem"
            | "/dev/ion"
            | "/dev/dma_heap"
            | "/dev/dri"
    ) || vpath.starts_with("/proc/")
        || vpath.starts_with("/sys/")
        || vpath.starts_with("/dev/pts/")
        || vpath.starts_with("/dev/fd/")
        || vpath.starts_with("/dev/dma_heap/")
        || vpath.starts_with("/dev/dri/")
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::symlink;

    #[test]
    fn normalizes_and_clamps_dotdot() {
        assert_eq!(normalize_virtual_path("/", "/etc/../etc/os-release"), "/etc/os-release");
        assert_eq!(normalize_virtual_path("/", "/../../../../etc/passwd"), "/etc/passwd");
        assert_eq!(normalize_virtual_path("/etc", "../bin/sh"), "/bin/sh");
        assert_eq!(normalize_virtual_path("/etc", "../../../../"), "/");
    }

    #[test]
    fn resolves_absolute_symlink_inside_rootfs() {
        let dir = std::env::temp_dir().join(format!("lar-vfs-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(dir.join("bin")).unwrap();
        fs::write(dir.join("bin/busybox"), b"stub").unwrap();
        symlink("/bin/busybox", dir.join("bin/sh")).unwrap();

        let vfs = Vfs::new(&dir, vec![]).unwrap();
        let followed = vfs.translate("/", "/bin/sh", true).unwrap();
        assert_eq!(followed.virtual_path, "/bin/busybox");
        assert_eq!(followed.host_path, vfs.rootfs().join("bin/busybox"));

        let unfollowed = vfs.translate("/", "/bin/sh", false).unwrap();
        assert_eq!(unfollowed.virtual_path, "/bin/sh");
        assert_eq!(unfollowed.host_path, vfs.rootfs().join("bin/sh"));

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn bind_mount_takes_precedence() {
        let base = std::env::temp_dir().join(format!("lar-vfs-bind-{}", std::process::id()));
        let rootfs = base.join("rootfs");
        let shared = base.join("shared");
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(&rootfs).unwrap();
        fs::create_dir_all(&shared).unwrap();

        let vfs = Vfs::new(
            &rootfs,
            vec![BindMount {
                host: shared.clone(),
                guest: "/run/lar".to_string(),
                read_only: false,
            }],
        )
        .unwrap();

        let mapped = vfs.translate("/", "/run/lar/wayland-0", true).unwrap();
        assert_eq!(mapped.host_path, fs::canonicalize(&shared).unwrap().join("wayland-0"));

        let _ = fs::remove_dir_all(&base);
    }
}
