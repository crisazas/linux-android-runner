pub mod backend;
pub mod elf;
pub mod mem;
pub mod seccomp;
pub mod syscalls;
pub mod vfs;
pub mod wayland_relay;

use std::fmt;
use std::io;
use std::path::PathBuf;

use backend::BackendMode;

#[derive(Debug, Clone)]
pub struct BindMount {
    pub host: PathBuf,
    pub guest: String,
    pub read_only: bool,
}

#[derive(Debug, Clone)]
pub struct RuntimeConfig {
    pub mode: BackendMode,
    pub rootfs: PathBuf,
    pub cwd: String,
    pub binds: Vec<BindMount>,
    pub env: Vec<(String, String)>,
    pub exec_shim: Option<PathBuf>,
    pub command: Vec<String>,
    pub verbose: bool,
}

#[derive(Debug)]
pub enum RuntimeError {
    InvalidConfig(String),
    PermissionDenied(String),
    Io(io::Error),
    Syscall { context: &'static str, err: io::Error },
}

impl fmt::Display for RuntimeError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            RuntimeError::InvalidConfig(msg) => write!(f, "invalid config: {msg}"),
            RuntimeError::PermissionDenied(msg) => write!(f, "permission denied: {msg}"),
            RuntimeError::Io(e) => write!(f, "I/O error: {e}"),
            RuntimeError::Syscall { context, err } => write!(f, "{context}: {err}"),
        }
    }
}

impl std::error::Error for RuntimeError {}

impl From<io::Error> for RuntimeError {
    fn from(err: io::Error) -> Self {
        RuntimeError::Io(err)
    }
}

pub fn run(config: &RuntimeConfig) -> Result<i32, RuntimeError> {
    if config.command.is_empty() {
        return Err(RuntimeError::InvalidConfig(
            "command must not be empty".to_string(),
        ));
    }
    if !config.rootfs.is_dir() {
        return Err(RuntimeError::InvalidConfig(format!(
            "rootfs directory does not exist: {}",
            config.rootfs.display()
        )));
    }

    let backend = backend::select_backend(config.mode);
    if config.verbose {
        eprintln!(
            "[core-runtime] backend={} rootfs={} cmd={:?}",
            backend.name(),
            config.rootfs.display(),
            config.command
        );
    }
    backend.run(config)
}
