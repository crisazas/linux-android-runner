pub mod root;
pub mod rootless;

use std::fmt;
use std::str::FromStr;

use crate::{RuntimeConfig, RuntimeError};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BackendMode {
    Auto,
    Root,
    Rootless,
}

impl fmt::Display for BackendMode {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            BackendMode::Auto => f.write_str("auto"),
            BackendMode::Root => f.write_str("root"),
            BackendMode::Rootless => f.write_str("rootless"),
        }
    }
}

impl FromStr for BackendMode {
    type Err = String;

    fn from_str(s: &str) -> Result<Self, Self::Err> {
        match s {
            "auto" => Ok(BackendMode::Auto),
            "root" => Ok(BackendMode::Root),
            "rootless" => Ok(BackendMode::Rootless),
            other => Err(format!(
                "invalid mode '{other}': expected one of 'auto', 'root', 'rootless'"
            )),
        }
    }
}

pub trait ContainerBackend {
    fn name(&self) -> &'static str;
    fn run(&self, config: &RuntimeConfig) -> Result<i32, RuntimeError>;
}

pub fn select_backend(mode: BackendMode) -> Box<dyn ContainerBackend> {
    match mode {
        BackendMode::Root => Box::new(root::RootBackend),
        BackendMode::Rootless => Box::new(rootless::RootlessBackend),
        BackendMode::Auto => {
            if is_effective_root() {
                Box::new(root::RootBackend)
            } else {
                Box::new(rootless::RootlessBackend)
            }
        }
    }
}

pub fn is_effective_root() -> bool {
    unsafe { libc::geteuid() == 0 }
}

pub fn decode_wait_status(status: libc::c_int) -> i32 {
    if libc::WIFEXITED(status) {
        libc::WEXITSTATUS(status)
    } else if libc::WIFSIGNALED(status) {
        128 + libc::WTERMSIG(status)
    } else {
        1
    }
}
