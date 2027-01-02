//! Runs the conformance contracts in `contracts/v1` against a compiler.
//!
//! Exit status: 0 passed, 1 a required case failed, 2 the run itself is broken.

mod admission;
mod args;
mod assertions;
mod branches;
mod compare;
mod library;
mod metamorphic;
mod process;
mod schema;
mod semantics;
mod smoke;
mod trace;

use std::path::{Path, PathBuf};
use std::process::ExitCode;

pub type Result<T> = std::result::Result<T, String>;

const USAGE: &str = "usage: atto-conformance COMMAND [OPTIONS]

  assertions
  branches       --compiler FILE --clang FILE
  admission      --validate | --backend llvm|graal --command ARGV [--timeout S] [--report FILE]
  semantics      --validate | --backend llvm|graal --command ARGV --revision SHA [--clang PATH]
                 [--run-command ARGV] [--timeout S] [--report FILE]
  compare        --llvm FILE --graal FILE [--llvm-revision SHA] [--graal-revision SHA]
                 [--require-suite-parity]
  metamorphic    --self-test | --command ARGV [--clang PATH] [--count N] [--seed N]
                 [--timeout S] [--report FILE]
  trace-validate --schema-only | FILE...
  trace-probe    --binary FILE [--repeat N] [--timeout S]
  smoke          --compiler FILE --clang FILE --source-sha SHA --report FILE
  library        --set libraries|alloc-collections --compiler FILE --clang FILE

ARGV is split like a shell would, never run by one, and contains {source} once.";

/// The repository this tool was built in.
fn repository() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../..")
}

fn main() -> ExitCode {
    let mut raw = std::env::args().skip(1);
    let command = raw.next().unwrap_or_default();
    let rest: Vec<String> = raw.collect();
    let root = repository();
    let contracts = root.join("contracts/v1");
    let semantics_root = contracts.join("semantics");
    let passed = match command.as_str() {
        "assertions" => assertions::main(&root.join("contracts/assert/v1"), &rest),
        "branches" => branches::main(&rest),
        "admission" => admission::main(&contracts, &rest),
        "semantics" => semantics::main(&semantics_root, &rest),
        "compare" => compare::main(&semantics_root, &rest),
        "metamorphic" => metamorphic::main(&rest),
        "trace-validate" => trace::validate_main(&semantics_root.join("traces"), &rest),
        "trace-probe" => trace::probe_main(&semantics_root.join("traces"), &rest),
        "smoke" => smoke::main(&root, &rest),
        "library" => library::main(&root, &rest),
        _ => Err(format!("unknown command {command:?}\n{USAGE}")),
    };
    match passed {
        Ok(true) => ExitCode::SUCCESS,
        Ok(false) => ExitCode::from(1),
        Err(error) => {
            eprintln!("atto-conformance {command}: {error}");
            ExitCode::from(2)
        }
    }
}

pub fn read(path: &Path) -> Result<Vec<u8>> {
    std::fs::read(path).map_err(|e| format!("{}: {e}", path.display()))
}

pub fn read_json(path: &Path) -> Result<serde_json::Value> {
    serde_json::from_slice(&read(path)?).map_err(|e| format!("{}: {e}", path.display()))
}

pub fn write_report(path: &str, report: &serde_json::Value) -> Result<()> {
    let path = Path::new(path);
    let text = serde_json::to_string_pretty(report).map_err(|e| e.to_string())? + "\n";
    if let Some(folder) = path.parent() {
        std::fs::create_dir_all(folder).map_err(|e| format!("{}: {e}", folder.display()))?;
    }
    std::fs::write(path, text).map_err(|e| format!("{}: {e}", path.display()))
}

pub fn hex(digest: impl AsRef<[u8]>) -> String {
    digest.as_ref().iter().map(|byte| format!("{byte:02x}")).collect()
}

/// The first `limit` characters.
pub fn clip(text: &str, limit: usize) -> String {
    text.chars().take(limit).collect()
}

pub fn is_commit(text: &str) -> bool {
    text.len() == 40 && text.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

/// A new directory that is removed when dropped.
pub struct Workspace(pub PathBuf);

impl Workspace {
    pub fn new(label: &str) -> Result<Self> {
        use std::sync::atomic::{AtomicU32, Ordering};
        static NEXT: AtomicU32 = AtomicU32::new(0);
        let name = format!("{label}-{}-{}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed));
        let path = std::env::temp_dir().join(name);
        std::fs::create_dir(&path).map_err(|e| format!("{}: {e}", path.display()))?;
        Ok(Self(path))
    }
}

impl Drop for Workspace {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}
