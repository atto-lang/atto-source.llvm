//! Runs three small programs through the real compiler and records what happened.
//!
//! The report states what this run observed. It does not prove where the
//! compiler binary came from, and it is not evidence of full language support.

use crate::args::Args;
use crate::process::{run_bounded, Outcome};
use crate::{hex, is_commit, read, write_report, Result, Workspace};
use regex::Regex;
use serde_json::{json, Value};
use sha2::{Digest, Sha256};
use std::path::Path;
use std::time::Duration;

const MOST_OUTPUT: usize = 32_768;
const NEGATIVE: &str = "pub fnc main(): int {\n  return nonexistent_symbol;\n}\n";
const POSITIVE: [(&str, &str, i32); 2] = [
    ("positive", "pub fnc main(): int {\n  return 20 + 22;\n}\n", 42),
    ("arithmetic", "pub fnc main(): int {\n  return 100 - (3 + 2) - 19;\n}\n", 76),
];

fn digest(path: &Path) -> Result<String> {
    Ok(hex(Sha256::digest(read(path)?)))
}

fn git(root: &Path, arguments: &[&str]) -> Result<String> {
    let folder = root.to_string_lossy().into_owned();
    let argv: Vec<String> = ["git", "-C", &folder].iter().chain(arguments).map(|word| word.to_string()).collect();
    let run = crate::process::run(&argv, Path::new("."), b"", Duration::from_secs(20));
    match run.finished()? {
        0 => Ok(run.out()),
        code => Err(format!("git failed: exit={code} {}", run.err().trim())),
    }
}

/// The commit that is really checked out. Changed tracked files are refused,
/// because then the commit does not say what was compiled.
fn checkout(root: &Path) -> Result<String> {
    let head = git(root, &["rev-parse", "--verify", "HEAD"])?.trim().to_string();
    if !is_commit(&head) {
        return Err("the checkout HEAD is not a commit SHA".into());
    }
    if !git(root, &["status", "--porcelain=v1", "--untracked-files=no"])?.is_empty() {
        return Err("tracked files differ from the checkout HEAD".into());
    }
    Ok(head)
}

/// A process result whose output is valid UTF-8. Broken output is not a
/// diagnostic, so it has no exit status and can neither pass nor be a rejection.
struct Observed {
    code: Option<i32>,
    stdout: String,
    stderr: String,
    run: Outcome,
    argv: Vec<String>,
}

fn observe(argv: &[String], limit: Duration, folder: &Path) -> Observed {
    let run = run_bounded(argv, folder, b"", limit, MOST_OUTPUT);
    let argv = argv.to_vec();
    match (std::str::from_utf8(&run.stdout), std::str::from_utf8(&run.stderr)) {
        (Ok(out), Ok(err)) => {
            let stderr = run.error.clone().unwrap_or_else(|| err.to_string());
            Observed { code: run.finished().ok(), stdout: out.to_string(), stderr, run, argv }
        }
        _ => Observed { code: None, stdout: String::new(), stderr: "invalid UTF-8 in process output".into(), run, argv },
    }
}

impl Observed {
    fn good(&self) -> bool {
        self.code == Some(0)
    }

    /// One line must both report an error and name the unknown symbol. An
    /// unrelated error next to an echo of the program does not count.
    fn rejected(&self) -> bool {
        let matches = |pattern: &str, text: &str| Regex::new(pattern).expect("fixed pattern").is_match(text);
        let text = format!("{}\n{}", self.stdout, self.stderr);
        let error = r"(?i)\b(error|undefined|undeclared|unresolved|unknown)\b|not found|cannot find";
        let crash = r"(?i)\b(segmentation fault|stack trace|traceback|fatal signal)\b";
        self.code.is_some_and(|code| code > 0)
            && text.lines().any(|line| line.contains("nonexistent_symbol") && matches(error, line))
            && !matches(crash, &text)
    }

    fn report(&self) -> Value {
        json!({"argv": self.argv, "exit_code": self.code, "stdout": self.stdout, "stderr": self.stderr,
            "output_truncated": self.run.truncated, "timeout": self.run.timed_out,
            "duration_ms": self.run.milliseconds})
    }
}

/// The linker's output must be a real file, not a link to something else.
fn is_program(path: &Path) -> bool {
    std::fs::symlink_metadata(path).is_ok_and(|file| file.is_file())
}

/// Links and runs the program that `compiled` holds as LLVM IR.
fn execute(compiled: &Observed, clang: &str, expected: i32, folder: &Path, case: &mut Value) -> Result<bool> {
    if !compiled.good() || !compiled.stdout.contains("define ") || !compiled.stdout.contains("main") {
        return Ok(false);
    }
    let (ir, program) = (folder.join("app.ll"), folder.join("app"));
    let _ = std::fs::remove_file(&program);
    std::fs::write(&ir, &compiled.stdout).map_err(|e| e.to_string())?;
    case["llvm_ir_sha256"] = digest(&ir)?.into();
    let argv = [clang, "-x", "ir", &ir.to_string_lossy(), "-o", &program.to_string_lossy()].map(String::from);
    let linked = observe(&argv, Duration::from_secs(90), folder);
    case["link"] = linked.report();
    if !linked.good() || !is_program(&program) {
        return Ok(false);
    }
    let before = digest(&program)?;
    let executed = observe(&[program.to_string_lossy().into_owned()], Duration::from_secs(10), folder);
    let after = if is_program(&program) { digest(&program)? } else { String::new() };
    case["execution"] = executed.report();
    case["linked_native_sha256"] = before.clone().into();
    case["post_execution_native_sha256"] = after.clone().into();
    Ok(executed.code == Some(expected) && before == after)
}

fn absolute_file<'a>(args: &'a Args, name: &str) -> Result<&'a str> {
    let path = args.required(name)?;
    if Path::new(path).is_absolute() && Path::new(path).is_file() {
        Ok(path)
    } else {
        Err(format!("--{name} must be the absolute path of a file"))
    }
}

pub fn main(root: &Path, raw: &[String]) -> Result<bool> {
    let args = Args::parse(raw, &["compiler", "clang", "source-sha", "report"], &[])?;
    let (compiler, clang) = (absolute_file(&args, "compiler")?, absolute_file(&args, "clang")?);
    let (claimed, report) = (args.required("source-sha")?, args.required("report")?);
    if !is_commit(claimed) {
        return Err("--source-sha must be a full lowercase commit SHA".into());
    }
    let actual = checkout(root).map_err(|e| format!("cannot read the checkout: {e}"))?;
    if actual != claimed {
        return Err("--source-sha is not the commit that is checked out".into());
    }
    let compiler_digest = digest(Path::new(compiler))?;
    let folder = Workspace::new("atto-smoke")?;
    let mut results = Vec::new();
    for (id, program, expected) in POSITIVE.into_iter().map(|(id, program, code)| (id, program, Some(code)))
        .chain([("negative", NEGATIVE, None)]) {
        let source = folder.0.join(format!("{id}.ores"));
        std::fs::write(&source, program).map_err(|e| e.to_string())?;
        let argv = [compiler.to_string(), source.to_string_lossy().into_owned()];
        let compiled = observe(&argv, Duration::from_secs(90), root);
        let mut case = json!({"id": id, "source_sha256": digest(&source)?, "compile": compiled.report()});
        let passed = match expected {
            Some(code) => execute(&compiled, clang, code, &folder.0, &mut case)?,
            None => compiled.rejected(),
        };
        println!("{} {id}", if passed { "PASS" } else { "FAIL" });
        case["passed"] = passed.into();
        results.push(case);
    }
    let good = results.iter().all(|case| case["passed"] == true);
    let variable = |name| std::env::var(name).ok();
    write_report(report, &json!({
        "schema_version": 1, "evidence_type": "real-compiler-smoke", "backend": "llvm",
        "source_commit_declared": claimed, "actual_git_checkout_sha": actual,
        "source_commit_binary_link_attested": false,
        "compiler_path": compiler, "compiler_artifact_sha256": compiler_digest,
        "compiler_artifact_kind": "llvm-native-executable",
        "clang_path": clang, "clang_sha256": digest(Path::new(clang))?,
        "platform": std::env::consts::OS, "runner_id": variable("GITHUB_RUN_ID"), "runner_sha": variable("GITHUB_SHA"),
        "compiler_verification": "real-process-observation-only", "cases": results, "ok": good}))?;
    Ok(good)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::process::sh;

    fn script(script: &str) -> Observed {
        observe(&sh(script), Duration::from_secs(20), Path::new("."))
    }

    fn says(code: i32, message: &str) -> Observed {
        observe(&["sh".into(), "-c".into(), format!("printf %s \"$1\" >&2; exit {code}"), "sh".into(), message.into()],
            Duration::from_secs(20), Path::new("."))
    }

    #[test]
    fn a_rejection_names_the_symbol_in_an_error_line() {
        assert!(says(1, "error: unknown identifier nonexistent_symbol").rejected());
        for (code, message) in [
            (0, "error: unknown identifier nonexistent_symbol"), (1, "error: unknown identifier"),
            (1, "nonexistent_symbol"), (1, "error: disk full\nsource text: nonexistent_symbol"),
            (1, "nonexistent_symbol\nunrelated error: disk full"), (1, "Traceback: error nonexistent_symbol"),
        ] {
            assert!(!says(code, message).rejected(), "{code} {message}");
        }
        assert!(!script("echo error: nonexistent_symbol >&2; kill -TERM $$").rejected());
    }

    #[test]
    fn broken_or_endless_output_neither_passes_nor_rejects() {
        for run in [
            script("printf '42\\377'"), script("printf 'error: unknown nonexistent_symbol\\377' >&2; exit 1"),
            script("while :; do echo error: nonexistent_symbol; done"),
            observe(&["/definitely/missing".into()], Duration::from_secs(1), Path::new(".")),
            observe(&sh("echo error: nonexistent_symbol; sleep 30"), Duration::from_millis(250), Path::new(".")),
        ] {
            assert!(run.code.is_none() && !run.good() && !run.rejected(), "{:?}", run.argv);
            assert!(run.stdout.len() <= MOST_OUTPUT);
        }
    }

    #[test]
    fn only_a_regular_file_is_a_program() {
        let folder = Workspace::new("atto-smoke-test").unwrap();
        let (file, link) = (folder.0.join("app"), folder.0.join("link"));
        assert!(!is_program(&file) && !is_program(&folder.0));
        std::fs::write(&file, "abc").unwrap();
        std::os::unix::fs::symlink(&file, &link).unwrap();
        assert!(is_program(&file) && !is_program(&link));
        assert_eq!(digest(&file).unwrap(), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    }

    fn repository() -> (Workspace, std::path::PathBuf) {
        let folder = Workspace::new("atto-smoke-git").unwrap();
        let file = folder.0.join("source.txt");
        std::fs::write(&file, "original").unwrap();
        git(&folder.0, &["init", "-q"]).unwrap();
        git(&folder.0, &["add", "source.txt"]).unwrap();
        git(&folder.0, &["-c", "user.name=Test", "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false",
            "commit", "-q", "-m", "fixture"]).unwrap();
        (folder, file)
    }

    #[test]
    fn a_checkout_with_changed_tracked_files_is_refused() {
        let (folder, file) = repository();
        let head = checkout(&folder.0).unwrap();
        std::fs::write(folder.0.join("untracked"), "generated").unwrap();
        assert_eq!(checkout(&folder.0), Ok(head));
        std::fs::write(file, "changed").unwrap();
        assert!(checkout(&folder.0).unwrap_err().contains("tracked files differ"));
    }

    #[test]
    fn a_wrong_or_missing_checkout_stops_before_the_compiler_runs() {
        let (folder, _) = repository();
        let empty = Workspace::new("atto-smoke-empty").unwrap();
        let report = folder.0.join("report.json");
        let raw = ["--compiler=/bin/sh", "--clang=/bin/sh", &format!("--source-sha={}", "0".repeat(40)),
            &format!("--report={}", report.display())].map(String::from);
        assert!(main(&folder.0, &raw).unwrap_err().contains("not the commit"));
        assert!(main(&empty.0, &raw).unwrap_err().contains("cannot read the checkout"));
        assert!(!report.exists());
    }

    #[test]
    fn a_program_must_be_compiled_linked_and_give_the_expected_status() {
        let (folder, _) = repository();
        let head = checkout(&folder.0).unwrap();
        let file = |name: &str, body: &str| {
            use std::os::unix::fs::PermissionsExt;
            let path = folder.0.join(name);
            std::fs::write(&path, format!("#!/bin/sh\n{body}\n")).unwrap();
            std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o755)).unwrap();
            path.display().to_string()
        };
        // The stand-in compiler prints a comment that the stand-in linker turns into a program.
        let compiler = file("compiler", "case $1 in *negative*) echo 'error: unknown nonexistent_symbol' >&2; exit 1;; \
            *positive*) n=42;; *) n=76;; esac; echo \"#define main() $n\"; echo \"exit $n\"");
        let linker = file("linker", "echo '#!/bin/sh' > \"$5\"; cat \"$3\" >> \"$5\"; chmod +x \"$5\"");
        let report = folder.0.join("report.json").display().to_string();
        let run = |compiler: &str, linker: &str| main(&folder.0, &[format!("--compiler={compiler}"),
            format!("--clang={linker}"), format!("--source-sha={head}"), format!("--report={report}")]);
        assert_eq!(run(&compiler, &linker), Ok(true));
        assert_eq!(crate::read_json(Path::new(&report)).unwrap()["ok"], true);
        assert_eq!(run(&compiler, "/usr/bin/true"), Ok(false));
        assert_eq!(run("/usr/bin/true", &linker), Ok(false));
        let wrong = file("wrong", "echo '#define main() 42'; echo 'exit 41'");
        assert_eq!(run(&wrong, &linker), Ok(false));
    }
}
