//! Runs a program with a time limit and bounded output. No shell.

use std::io::{Read, Write};
use std::os::unix::process::{CommandExt, ExitStatusExt};
use std::path::Path;
use std::process::{Command, Stdio};
use std::sync::mpsc;
use std::time::{Duration, Instant};

#[derive(Debug, Default)]
pub struct Outcome {
    /// The exit status, or minus the signal number. None when the program did
    /// not start, ran out of time or wrote too much.
    pub code: Option<i32>,
    pub stdout: Vec<u8>,
    pub stderr: Vec<u8>,
    pub timed_out: bool,
    pub truncated: bool,
    /// Why the program could not be run.
    pub error: Option<String>,
    pub milliseconds: u64,
}

impl Outcome {
    pub fn out(&self) -> String {
        String::from_utf8_lossy(&self.stdout).into_owned()
    }

    pub fn err(&self) -> String {
        String::from_utf8_lossy(&self.stderr).into_owned()
    }

    /// The exit status, or what kept the program from having one.
    pub fn finished(&self) -> Result<i32, String> {
        match (&self.error, self.code) {
            (Some(error), _) => Err(error.clone()),
            (None, Some(code)) => Ok(code),
            (None, None) if self.timed_out => Err("timed out".into()),
            (None, None) => Err("wrote too much output".into()),
        }
    }
}

const MOST_OUTPUT: usize = 64 << 20;

pub fn run(argv: &[String], folder: &Path, input: &[u8], limit: Duration) -> Outcome {
    run_bounded(argv, folder, input, limit, MOST_OUTPUT)
}

/// The program gets its own process group, so a program that hangs is stopped
/// together with the processes it started. This is not a sandbox.
pub fn run_bounded(argv: &[String], folder: &Path, input: &[u8], limit: Duration, most: usize) -> Outcome {
    let start = Instant::now();
    let mut outcome = Outcome::default();
    let spawned = Command::new(&argv[0])
        .args(&argv[1..])
        .current_dir(folder)
        .stdin(if input.is_empty() { Stdio::null() } else { Stdio::piped() })
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .process_group(0)
        .spawn();
    let mut child = match spawned {
        Ok(child) => child,
        Err(error) => {
            outcome.error = Some(format!("{}: {error}", argv[0]));
            return outcome;
        }
    };
    if let Some(mut pipe) = child.stdin.take() {
        let input = input.to_vec();
        // A program may exit without reading its input; that is not an error here.
        std::thread::spawn(move || drop(pipe.write_all(&input)));
    }
    let (send, receive) = mpsc::channel::<(bool, Vec<u8>)>();
    let pipes: [(bool, Box<dyn Read + Send>); 2] = [
        (false, Box::new(child.stdout.take().expect("stdout is piped"))),
        (true, Box::new(child.stderr.take().expect("stderr is piped"))),
    ];
    for (diagnostic, mut pipe) in pipes {
        let send = send.clone();
        std::thread::spawn(move || {
            let mut buffer = [0; 8192];
            while let Ok(size @ 1..) = pipe.read(&mut buffer) {
                if send.send((diagnostic, buffer[..size].to_vec())).is_err() {
                    break;
                }
            }
        });
    }
    drop(send);
    loop {
        match receive.recv_timeout(limit.saturating_sub(start.elapsed())) {
            Ok((diagnostic, chunk)) => {
                let target = if diagnostic { &mut outcome.stderr } else { &mut outcome.stdout };
                let room = most - target.len();
                target.extend(&chunk[..chunk.len().min(room)]);
                if chunk.len() > room {
                    outcome.truncated = true;
                    break;
                }
            }
            Err(mpsc::RecvTimeoutError::Timeout) => {
                outcome.timed_out = true;
                break;
            }
            Err(mpsc::RecvTimeoutError::Disconnected) => break,
        }
    }
    // Both pipes can be closed while the program still runs.
    while !outcome.timed_out && !outcome.truncated {
        match child.try_wait() {
            Ok(Some(status)) => {
                outcome.code = status.code().or_else(|| status.signal().map(|signal| -signal));
                break;
            }
            Ok(None) if start.elapsed() < limit => std::thread::sleep(Duration::from_millis(2)),
            Ok(None) => outcome.timed_out = true,
            Err(error) => {
                outcome.error = Some(error.to_string());
                break;
            }
        }
    }
    if outcome.code.is_none() {
        // SAFETY: the group belongs to our child, which has not been waited for.
        unsafe { libc::kill(-(child.id() as libc::pid_t), libc::SIGKILL) };
        let _ = child.wait();
    }
    outcome.milliseconds = start.elapsed().as_millis() as u64;
    outcome
}

#[cfg(test)]
pub fn sh(script: &str) -> Vec<String> {
    ["sh", "-c", script].map(String::from).to_vec()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn run_script(script: &str, limit: Duration, most: usize) -> Outcome {
        run_bounded(&sh(script), Path::new("."), b"", limit, most)
    }

    #[test]
    fn status_signal_and_streams_are_reported() {
        let outcome = run_script("printf out; printf err >&2; exit 3", Duration::from_secs(20), 100);
        assert_eq!((outcome.code, outcome.out(), outcome.err()), (Some(3), "out".into(), "err".into()));
        assert_eq!(run_script("kill -TERM $$", Duration::from_secs(20), 100).code, Some(-15));
    }

    #[test]
    fn input_reaches_the_program() {
        let outcome = run(&["cat".into()], Path::new("."), &[b'x'; 300_000], Duration::from_secs(20));
        assert_eq!((outcome.code, outcome.stdout.len()), (Some(0), 300_000));
    }

    #[test]
    fn output_is_bounded() {
        let outcome = run_script("while :; do echo xxxxxxxx; done", Duration::from_secs(20), 1000);
        assert!(outcome.truncated && !outcome.timed_out && outcome.code.is_none());
        assert_eq!(outcome.stdout.len(), 1000);
    }

    #[test]
    fn a_time_limit_stops_the_program_and_its_children() {
        for script in ["sleep 30 & sleep 30", "exec >&- 2>&-; sleep 30"] {
            let outcome = run_script(script, Duration::from_millis(250), 1000);
            assert!(outcome.timed_out && outcome.finished().is_err(), "{script}");
            assert!(outcome.milliseconds < 10_000, "{script}");
        }
    }

    #[test]
    fn a_missing_program_is_an_error() {
        let outcome = run(&["/definitely/missing".into()], Path::new("."), b"", Duration::from_secs(1));
        assert!(outcome.code.is_none() && outcome.finished().is_err());
    }
}
