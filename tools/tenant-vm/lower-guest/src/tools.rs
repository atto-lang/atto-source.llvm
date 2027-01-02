//! Runs compilers on input that a tenant chose: with limits on time, memory and output, and a clean environment.
use crate::{refuse, Refused};
use std::io::Read;
use std::os::unix::process::{CommandExt, ExitStatusExt};
use std::process::{Child, Command, Stdio};
use std::time::{Duration, Instant};

const MAX_OUTPUT_BYTES: u64 = 256 << 20;

#[repr(C)]
struct Limit {
    soft: u64,
    hard: u64,
}
extern "C" {
    fn setrlimit(resource: i32, limit: *const Limit) -> i32;
    fn kill(process: i32, signal: i32) -> i32;
}
const SIGKILL: i32 = 9;
// The same numbers on Linux (x86-64, arm64) and macOS.
const RLIMIT_CPU: i32 = 0;
const RLIMIT_FSIZE: i32 = 1;
const RLIMIT_CORE: i32 = 4;
#[cfg(target_os = "linux")]
const RLIMIT_AS: i32 = 9;

pub struct Limits {
    pub seconds: u64,
    /// Linux only. macOS does not enforce a limit on address space.
    pub memory_bytes: u64,
}

/// Ends the tool and whatever it started, also if this is dropped on the way out.
struct Running(Child);
impl Running {
    fn end(&mut self) {
        // SAFETY: the child leads its own process group and was not reaped, so the number still means that group.
        unsafe { kill(-(self.0.id() as i32), SIGKILL) };
        let _ = self.0.wait();
    }
}

/// Reads at most the limit and one byte more, so that the caller can tell that there was too much.
fn collect(from: impl Read + Send + 'static) -> std::thread::JoinHandle<std::io::Result<Vec<u8>>> {
    std::thread::spawn(move || {
        let mut out = Vec::new();
        from.take(MAX_OUTPUT_BYTES + 1).read_to_end(&mut out)?;
        Ok(out)
    })
}

/// For work on a tenant's input that happens in this process. What it starts is limited as well.
pub fn limit_this_process(limits: &Limits) -> Result<(), Refused> {
    for (resource, limit) in &limits.all() {
        // SAFETY: `limit` outlives the call.
        if unsafe { setrlimit(*resource, limit) } != 0 {
            return refuse(format!("cannot limit this process: {}", std::io::Error::last_os_error()));
        }
    }
    Ok(())
}

impl Limits {
    fn all(&self) -> Vec<(i32, Limit)> {
        vec![
            (RLIMIT_CPU, Limit { soft: self.seconds, hard: self.seconds + 2 }),
            (RLIMIT_CORE, Limit { soft: 0, hard: 0 }),
            (RLIMIT_FSIZE, Limit { soft: MAX_OUTPUT_BYTES, hard: MAX_OUTPUT_BYTES }),
            #[cfg(target_os = "linux")]
            (RLIMIT_AS, Limit { soft: self.memory_bytes, hard: self.memory_bytes }),
        ]
    }

    pub fn run<A: AsRef<std::ffi::OsStr>>(&self, stage: &str, tool: &str, arguments: &[A]) -> Result<Vec<u8>, Refused> {
        let limits = self.all();
        let path = std::env::var_os("PATH").unwrap_or_else(|| "/usr/bin:/bin".into());
        let mut command = Command::new(tool);
        command.args(arguments).env_clear().env("PATH", path).env("LC_ALL", "C").process_group(0);
        command.stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::piped());
        // SAFETY: setrlimit is async-signal-safe, and nothing here allocates.
        unsafe {
            command.pre_exec(move || {
                for (resource, limit) in &limits {
                    if setrlimit(*resource, limit) != 0 {
                        return Err(std::io::Error::last_os_error());
                    }
                }
                Ok(())
            });
        }
        let child = command.spawn().or_else(|error| refuse(format!("{stage}: cannot run {tool}: {error}")))?;
        let mut running = Running(child);
        let (Some(out), Some(errors)) = (running.0.stdout.take(), running.0.stderr.take()) else {
            running.end();
            return refuse(format!("{stage}: no pipes"));
        };
        let (out, errors) = (collect(out), collect(errors));
        let give_up = Instant::now() + Duration::from_secs(self.seconds * 2);
        let status = loop {
            match running.0.try_wait() {
                Ok(Some(status)) => break status,
                Ok(None) if Instant::now() < give_up => std::thread::sleep(Duration::from_millis(2)),
                Ok(None) => {
                    running.end();
                    return refuse(format!("{stage}: over the {}s time limit", self.seconds * 2));
                }
                Err(error) => {
                    running.end();
                    return refuse(format!("{stage}: {error}"));
                }
            }
        };
        let text = |from: std::thread::JoinHandle<std::io::Result<Vec<u8>>>| match from.join() {
            Ok(Ok(text)) if text.len() as u64 <= MAX_OUTPUT_BYTES => Ok(text),
            _ => refuse(format!("{stage}: cannot read the output, or it is too long")),
        };
        let (out, errors) = (text(out)?, text(errors)?);
        if status.success() {
            return Ok(out);
        }
        let errors = String::from_utf8_lossy(&errors);
        let tail: String = errors.chars().skip(errors.chars().count().saturating_sub(1600)).collect();
        let how = match status.signal() {
            Some(signal) => format!("signal {signal}"),
            None => format!("exit {}", status.code().unwrap_or(-1)),
        };
        refuse(format!("{stage} failed, {how}: {tail}"))
    }

    pub fn text<A: AsRef<std::ffi::OsStr>>(&self, stage: &str, tool: &str, arguments: &[A]) -> Result<String, Refused> {
        String::from_utf8(self.run(stage, tool, arguments)?)
            .or_else(|_| refuse(format!("{stage}: the output is not UTF-8")))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const LIMITS: Limits = Limits { seconds: 1, memory_bytes: 4 << 30 };

    #[test]
    fn gives_back_output_and_failures() {
        assert_eq!(LIMITS.run("s", "sh", &["-c", "echo hi"]).unwrap(), b"hi\n");
        let failed = LIMITS.run("s", "sh", &["-c", "echo no >&2; exit 3"]).unwrap_err().0;
        assert_eq!(failed, "s failed, exit 3: no\n");
        assert!(LIMITS.run("s", "/missing", &[] as &[&str]).unwrap_err().0.contains("cannot run"));
    }

    #[test]
    fn environment_is_clean() {
        std::env::set_var("ATTO_LOWER_GUEST_TEST", "leaked");
        assert!(!LIMITS.text("s", "env", &[] as &[&str]).unwrap().contains("leaked"));
    }

    #[test]
    fn ends_a_tool_that_does_not() {
        let start = Instant::now();
        let busy = LIMITS.run("s", "sh", &["-c", "while :; do :; done"]).unwrap_err().0;
        assert!(busy.contains("signal") || busy.contains("time limit"), "{busy}");
        // The process that holds the pipe is one that the tool started.
        let idle = LIMITS.run("s", "sh", &["-c", "sleep 60 & sleep 60"]).unwrap_err().0;
        assert!(idle.contains("time limit"), "{idle}");
        assert!(start.elapsed() < Duration::from_secs(20));
    }
}
