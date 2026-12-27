use std::env;
use std::path::PathBuf;
use std::process::ExitCode;
use std::str::FromStr;

use core_runtime::backend::BackendMode;
use core_runtime::{BindMount, RuntimeConfig};

fn print_usage() {
    eprintln!(
        "Usage: core-runtime [OPTIONS] --rootfs <DIR> [--] <COMMAND> [ARGS...]\n\
         \n\
         Options:\n\
         \x20 --mode <auto|root|rootless>   Execution backend (default: auto)\n\
         \x20 --rootfs <DIR>                Path to guest Linux rootfs directory\n\
         \x20 --cwd <VIRTUAL_DIR>           Initial working directory inside guest (default: /)\n\
         \x20 --bind <HOST:GUEST[:ro]>      Bind mount a host path into the guest\n\
         \x20 --env <KEY=VALUE>             Set an environment variable inside the guest\n\
         \x20 --exec-shim <SO_PATH>         Path to liblar_exec_shim.so for nested rootless execve\n\
         \x20 -v, --verbose                 Enable verbose supervisor / runtime logging\n\
         \x20 -h, --help                    Show this help message"
    );
}

fn parse_bind(spec: &str) -> Result<BindMount, String> {
    let parts: Vec<&str> = spec.split(':').collect();
    match parts.as_slice() {
        [host, guest] if !host.is_empty() && !guest.is_empty() => Ok(BindMount {
            host: PathBuf::from(host),
            guest: (*guest).to_string(),
            read_only: false,
        }),
        [host, guest, mode] if !host.is_empty() && !guest.is_empty() => {
            let read_only = match *mode {
                "ro" => true,
                "rw" => false,
                other => return Err(format!("invalid bind option '{other}': expected 'ro' or 'rw'")),
            };
            Ok(BindMount {
                host: PathBuf::from(host),
                guest: (*guest).to_string(),
                read_only,
            })
        }
        _ => Err(format!(
            "invalid --bind spec '{spec}': expected HOST:GUEST or HOST:GUEST:ro"
        )),
    }
}

fn parse_args() -> Result<Option<RuntimeConfig>, String> {
    let mut args = env::args().skip(1);
    let mut mode = BackendMode::Auto;
    let mut rootfs: Option<PathBuf> = None;
    let mut cwd = "/".to_string();
    let mut binds = Vec::new();
    let mut env_vars = Vec::new();
    let mut exec_shim: Option<PathBuf> = None;
    let mut verbose = false;
    let mut command = Vec::new();

    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-h" | "--help" => {
                print_usage();
                return Ok(None);
            }
            "-v" | "--verbose" => verbose = true,
            "--mode" => {
                let val = args.next().ok_or("--mode requires a value")?;
                mode = BackendMode::from_str(&val)?;
            }
            "--rootfs" => {
                let val = args.next().ok_or("--rootfs requires a directory path")?;
                rootfs = Some(PathBuf::from(val));
            }
            "--cwd" => {
                cwd = args.next().ok_or("--cwd requires a path")?;
            }
            "--bind" => {
                let val = args.next().ok_or("--bind requires HOST:GUEST[:ro]")?;
                binds.push(parse_bind(&val)?);
            }
            "--env" => {
                let val = args.next().ok_or("--env requires KEY=VALUE")?;
                let (k, v) = val
                    .split_once('=')
                    .ok_or_else(|| format!("invalid --env '{val}': expected KEY=VALUE"))?;
                env_vars.push((k.to_string(), v.to_string()));
            }
            "--exec-shim" => {
                let val = args.next().ok_or("--exec-shim requires a .so path")?;
                exec_shim = Some(PathBuf::from(val));
            }
            "--" => {
                command.extend(args);
                break;
            }
            other if other.starts_with('-') => {
                return Err(format!("unknown option '{other}' (use -- before guest command)"));
            }
            first_cmd => {
                command.push(first_cmd.to_string());
                command.extend(args);
                break;
            }
        }
    }

    let rootfs = rootfs.ok_or("missing required option --rootfs <DIR>")?;
    if command.is_empty() {
        return Err("missing guest command to execute".to_string());
    }

    Ok(Some(RuntimeConfig {
        mode,
        rootfs,
        cwd,
        binds,
        env: env_vars,
        exec_shim,
        command,
        verbose,
    }))
}

fn main() -> ExitCode {
    let config = match parse_args() {
        Ok(Some(cfg)) => cfg,
        Ok(None) => return ExitCode::SUCCESS,
        Err(msg) => {
            eprintln!("error: {msg}");
            print_usage();
            return ExitCode::from(2);
        }
    };

    match core_runtime::run(&config) {
        Ok(code) => ExitCode::from((code & 0xff) as u8),
        Err(err) => {
            eprintln!("error: {err}");
            ExitCode::from(1)
        }
    }
}
