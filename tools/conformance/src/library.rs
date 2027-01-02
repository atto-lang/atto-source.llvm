//! Compiles, links and runs the guest programs of the compiler-owned library.
//!
//! The leading comments of each program say what must happen:
//!
//! - `// flags: ...` adds compiler flags
//! - `// expect-exit: N` is the exit status of the compiled program
//! - `// expect-stdout-json: "..."` is its exact output, as a JSON string
//! - `// expect-reject` means that the compiler must refuse the program
//! - `// expect-error: ...` and `// expect-error-llvm: ...` mean the same, and
//!   the diagnostic must contain the text

use crate::args::{split, Args};
use crate::process::{run, Outcome};
use crate::{clip, read, Result, Workspace};
use std::path::{Path, PathBuf};
use std::time::Duration;

const RUNTIME: [&str; 4] = ["NativeRecordRegion", "NativeStringRegion", "NativeIntArrayRegion", "NativeOwnedNominalSum"];
const LIMIT: Duration = Duration::from_secs(120);

/// A folder of programs, and those that must be in it.
struct Set {
    name: &'static str,
    folder: &'static str,
    runs: &'static [&'static str],
    refused: &'static [&'static str],
}

const SETS: [Set; 2] = [
    Set {
        name: "libraries",
        folder: "tests/atto_libraries",
        runs: &[
            "core_num", "core_cmp", "core_option_result", "core_mem", "core_mem_align_edges", "alloc_arena", "std_io",
            "std_path_posix", "std_path_windows", "aliases",
        ],
        refused: &[
            "neg_unknown_core", "neg_unknown_std", "neg_traversal", "neg_nested", "neg_private", "neg_dotted_selector",
            "neg_ores_selector",
        ],
    },
    Set {
        name: "alloc-collections",
        folder: "tests/fixtures/alloc-collections-v1",
        runs: &["bitset", "map", "map-keyed"],
        refused: &["linked_list", "unknown", "traversal", "map-wasm32", "map-thumbv7m"],
    },
];

#[derive(Debug, Default, PartialEq)]
struct Case {
    flags: Vec<String>,
    exit: Option<i32>,
    stdout: Option<String>,
    refused: bool,
    errors: Vec<String>,
}

impl Case {
    fn parse(source: &str) -> Result<Self> {
        let mut case = Self::default();
        for line in source.lines().map_while(|line| line.strip_prefix("//")) {
            let line = line.trim();
            let (key, value) = line.split_once(':').unwrap_or((line, ""));
            let value = value.trim();
            match key {
                "flags" => case.flags = split(value)?,
                "expect-exit" => case.exit = Some(value.parse().map_err(|_| format!("bad exit status {value:?}"))?),
                "expect-stdout-json" => {
                    case.stdout = Some(serde_json::from_str(value).map_err(|e| format!("bad expected output: {e}"))?);
                }
                "expect-reject" => case.refused = true,
                "expect-error" | "expect-error-llvm" if value.is_empty() => return Err(format!("{key} has no text")),
                "expect-error" | "expect-error-llvm" => {
                    case.refused = true;
                    case.errors.push(value.to_string());
                }
                _ => {}
            }
        }
        if case.refused == (case.exit.is_some() || case.stdout.is_some()) {
            return Err("must expect either an exit status or a refusal".into());
        }
        Ok(case)
    }

    /// A refusal exits normally, says why, and leaves no output. A crash is not one.
    fn check_refusal(&self, compiled: &Outcome) -> Result<()> {
        let said = compiled.err();
        let missing: Vec<_> = self.errors.iter().filter(|text| !said.contains(text.as_str())).collect();
        if compiled.finished()? > 0 && !said.trim().is_empty() && compiled.stdout.is_empty() && missing.is_empty() {
            return Ok(());
        }
        Err(format!("expected a refusal containing {missing:?}, got {}", describe(compiled)))
    }

    fn check_run(&self, ran: &Outcome) -> Result<()> {
        if Some(ran.finished()?) != self.exit {
            return Err(format!("expected exit {:?}, got {}", self.exit, describe(ran)));
        }
        match &self.stdout {
            Some(text) if text.as_bytes() != ran.stdout => Err(format!("printed {:?} instead of {text:?}", ran.out())),
            _ => Ok(()),
        }
    }
}

fn describe(outcome: &Outcome) -> String {
    format!("{:?}: {}", outcome.finished(), clip(outcome.err().trim(), 400))
}

fn good(argv: &[&str], folder: &Path) -> Result<Outcome> {
    let argv: Vec<String> = argv.iter().map(|word| word.to_string()).collect();
    let outcome = run(&argv, folder, b"", LIMIT);
    match outcome.finished()? {
        0 => Ok(outcome),
        _ => Err(format!("{} failed, {}", argv[0], describe(&outcome))),
    }
}

/// The programs of a set by name, in order. The named ones must be there.
fn load(set: &Set, folder: &Path) -> Result<Vec<(String, Case)>> {
    let mut cases = Vec::new();
    for entry in std::fs::read_dir(folder).map_err(|e| format!("{}: {e}", folder.display()))? {
        let path = entry.map_err(|e| e.to_string())?.path();
        if path.extension().is_some_and(|kind| kind == "atto") {
            let name = path.file_stem().unwrap_or_default().to_string_lossy().into_owned();
            let source = String::from_utf8(read(&path)?).map_err(|e| format!("{name}: {e}"))?;
            cases.push((name.clone(), Case::parse(&source).map_err(|e| format!("{name}: {e}"))?));
        }
    }
    cases.sort_by(|a, b| a.0.cmp(&b.0));
    for (names, refused) in [(set.runs, false), (set.refused, true)] {
        for name in names {
            match cases.iter().find(|(other, _)| other == name) {
                None => return Err(format!("{name}.atto is missing")),
                Some((_, case)) if case.refused != refused => return Err(format!("{name}.atto expects the wrong thing")),
                _ => {}
            }
        }
    }
    Ok(cases)
}

pub fn main(root: &Path, raw: &[String]) -> Result<bool> {
    let args = Args::parse(raw, &["set", "compiler", "clang"], &[])?;
    let name = args.required("set")?;
    let set = SETS.iter().find(|set| set.name == name).ok_or_else(|| format!("unknown set {name:?}"))?;
    let compiler = std::fs::canonicalize(args.required("compiler")?).map_err(|e| format!("the compiler: {e}"))?;
    let (compiler, clang) = (compiler.to_string_lossy().into_owned(), args.required("clang")?);
    let folder = root.join(set.folder);
    let cases = load(set, &folder)?;
    let work = Workspace::new("atto-library")?;
    let sources = root.join("src/main/cpp");
    let include = sources.to_string_lossy();
    let mut objects = Vec::new();
    for unit in RUNTIME {
        let source = sources.join(format!("oreslang/runtime/{unit}.c"));
        let object = format!("{unit}.o");
        good(&[clang, "-O1", "-std=c11", "-I", &include, "-c", &source.to_string_lossy(), "-o", &object], &work.0)?;
        objects.push(object);
    }
    let check = |name: &str, case: &Case| -> Result<()> {
        let mut argv = vec![compiler.clone()];
        argv.extend(case.flags.iter().cloned());
        argv.push(format!("{name}.atto"));
        let compiled = run(&argv, &folder, b"", LIMIT);
        if case.refused {
            return case.check_refusal(&compiled);
        }
        if compiled.finished()? != 0 {
            return Err(format!("does not compile, {}", describe(&compiled)));
        }
        let (ir, object) = (format!("{name}.ll"), format!("{name}.guest.o"));
        std::fs::write(work.0.join(&ir), &compiled.stdout).map_err(|e| e.to_string())?;
        good(&[clang, "-Wno-override-module", "-x", "ir", &ir, "-c", "-o", &object], &work.0)?;
        let program: PathBuf = work.0.join(name);
        let program = program.to_string_lossy();
        let mut link = vec![clang, object.as_str()];
        link.extend(objects.iter().map(String::as_str));
        link.extend(["-o", &program]);
        good(&link, &work.0)?;
        case.check_run(&run(&[program.into_owned()], &work.0, b"", LIMIT))
    };
    let mut failed = 0;
    for (name, case) in &cases {
        match check(name, case) {
            Ok(()) if case.refused => println!("PASS {name}.atto (refused)"),
            Ok(()) => println!("PASS {name}.atto (exit {})", case.exit.unwrap_or_default()),
            Err(error) => {
                failed += 1;
                println!("FAIL {name}.atto: {error}");
            }
        }
    }
    println!("{}: {}/{} passed", set.name, cases.len() - failed, cases.len());
    Ok(failed == 0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn outcome(code: i32, stdout: &str, stderr: &str) -> Outcome {
        Outcome { code: Some(code), stdout: stdout.into(), stderr: stderr.into(), ..Outcome::default() }
    }

    #[test]
    fn headers_say_what_must_happen() {
        let case = Case::parse("// flags: --a 'b c'\n// expect-exit: 7\n// expect-stdout-json: \"x\\n\"\nfnc\n// expect-reject\n");
        let wanted = Case {
            flags: vec!["--a".into(), "b c".into()],
            exit: Some(7),
            stdout: Some("x\n".into()),
            ..Case::default()
        };
        assert_eq!(case.unwrap(), wanted);
        let case = Case::parse("// expect-error: one: two\n// expect-error-llvm: three\n").unwrap();
        assert!(case.refused && case.errors == ["one: two", "three"]);
    }

    #[test]
    fn a_program_without_one_clear_expectation_is_an_error() {
        for source in [
            "", "// a comment", "pub fnc main\n// expect-exit: 1", "// expect-exit: x", "// expect-error:",
            "// expect-stdout-json: \"x\"\n// expect-reject", "// expect-exit: 1\n// expect-error: no",
        ] {
            assert!(Case::parse(source).is_err(), "{source}");
        }
    }

    #[test]
    fn a_refusal_needs_a_message_and_no_output() {
        let case = Case::parse("// expect-error: no such module\n").unwrap();
        assert!(case.check_refusal(&outcome(1, "", "error: no such module x")).is_ok());
        for bad in [
            outcome(0, "", "no such module"), outcome(1, "define", "no such module"), outcome(1, "", "other"),
            outcome(1, "", ""), outcome(-11, "", "no such module"), Outcome { timed_out: true, ..Outcome::default() },
        ] {
            assert!(case.check_refusal(&bad).is_err(), "{bad:?}");
        }
        assert!(Case::parse("// expect-reject\n").unwrap().check_refusal(&outcome(1, "", " \n")).is_err());
    }

    #[test]
    fn a_run_needs_the_exit_status_and_the_exact_output() {
        let case = Case::parse("// expect-exit: 42\n// expect-stdout-json: \"a\"\n").unwrap();
        assert!(case.check_run(&outcome(42, "a", "")).is_ok());
        for bad in [outcome(0, "a", ""), outcome(42, "a\n", ""), outcome(-6, "a", "")] {
            assert!(case.check_run(&bad).is_err(), "{bad:?}");
        }
    }

    #[test]
    fn every_set_has_its_programs() {
        for set in &SETS {
            load(set, &crate::repository().join(set.folder)).unwrap();
        }
    }

    #[test]
    fn a_missing_or_reversed_program_is_an_error() {
        let work = Workspace::new("library-load").unwrap();
        let set = Set { name: "", folder: "", runs: &["good"], refused: &["bad"] };
        let write = |name: &str, text: &str| std::fs::write(work.0.join(name), text).unwrap();
        write("good.atto", "// expect-exit: 0\n");
        assert!(load(&set, &work.0).is_err());
        write("bad.atto", "// expect-reject\n");
        assert_eq!(load(&set, &work.0).unwrap().len(), 2);
        write("bad.atto", "// expect-exit: 0\n");
        assert!(load(&set, &work.0).is_err());
    }
}
