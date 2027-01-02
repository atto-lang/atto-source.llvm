//! `--check SOURCE --index NEW_FILE --index-unit UNIT`, the form in which
//! atto-index asks every compiler for facts (its docs/FACTS_V1.md).
use std::{
    fs,
    path::PathBuf,
    process::Command,
    sync::atomic::{AtomicUsize, Ordering},
};

const MANIFEST: &str = "[package]\nname = \"@acme.demo.app\"\nversion = \"1.0.0\"\n";
const MATH: &str = "pub fnc square(int x): int { return x * x; }\n";
/// SHA-256 of `MATH`.
const MATH_HASH: &str = "b8f4a640f8730e340594e9103a0a4568702aba8d8856961b14e760be8814e1ec";
const MAIN: &str = "import fnc square from \"./math.atto\";
pub fnc main(): int {
  val nine = square(3);
  return nine;
}
";
const ARGS: [&str; 6] = [
    "--check",
    "src/main.atto",
    "--index",
    "facts.jsonl",
    "--index-unit",
    "src/main.atto",
];

struct Tree(PathBuf);
impl Drop for Tree {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}
impl Tree {
    fn new(main: &str) -> Self {
        static NEXT: AtomicUsize = AtomicUsize::new(0);
        let number = NEXT.fetch_add(1, Ordering::Relaxed);
        let name = format!("atto-llvm-index-{}-{number}", std::process::id());
        let root = std::env::temp_dir().join(name);
        fs::create_dir(&root).expect("exclusive test directory");
        fs::create_dir(root.join("src")).unwrap();
        for (name, text) in [
            (".atto.pkg.toml", MANIFEST),
            ("src/math.atto", MATH),
            ("src/main.atto", main),
        ] {
            fs::write(root.join(name), text).unwrap();
        }
        Self(root)
    }
    /// The exit status and what the compiler says.
    fn run(&self, args: &[&str]) -> (Option<i32>, String) {
        let out = Command::new(env!("CARGO_BIN_EXE_atto-llvm"))
            .current_dir(&self.0)
            .args(args)
            .output()
            .unwrap();
        let error = String::from_utf8_lossy(&out.stderr).into_owned();
        (out.status.code(), error)
    }
    fn facts(&self) -> Option<String> {
        fs::read_to_string(self.0.join("facts.jsonl")).ok()
    }
}

#[test]
fn facts_name_this_compiler_its_commit_and_the_files_that_were_read() {
    let tree = Tree::new(MAIN);
    let commit = "0123456789abcdef0123456789abcdef01234567";
    let args = [&ARGS[..], &["--compiler-git-sha", commit]].concat();
    assert_eq!(tree.run(&args), (Some(0), String::new()));
    let facts = tree.facts().unwrap();
    let unit = facts.lines().next().unwrap();
    for part in [
        r#""schema":"atto-index-facts-v1","unit":"src/main.atto""#.to_owned(),
        r#""compiler":"atto-source.llvm""#.to_owned(),
        format!(r#""compiler_git_sha":"{commit}""#),
        r#""outcome":"accepted""#.to_owned(),
        format!(r#""dependencies":[{{"unit":"src/math.atto","sha256":"{MATH_HASH}"}}]"#),
    ] {
        assert!(unit.contains(&part), "{part}: {unit}");
    }
    let row = |kind: &str, part: &str| {
        let start = format!("{{\"kind\":\"{kind}\"");
        let mut rows = facts.lines().filter(|row| row.starts_with(&start));
        assert!(rows.any(|row| row.contains(part)), "{kind} {part}: {facts}");
    };
    row("function", r#""id":"main/0""#);
    row("binding", "nine");
    row("call", r#""callee":"src/math.atto::square/1""#);
}

#[test]
fn a_refused_program_has_one_record_that_says_why() {
    let tree = Tree::new("pub fnc main(): int { return missing; }\n");
    let (status, error) = tree.run(&ARGS);
    assert_eq!(status, Some(1), "{error}");
    let facts = tree.facts().unwrap();
    assert_eq!(facts.lines().count(), 1, "{facts}");
    for part in [r#""outcome":"rejected""#, "missing"] {
        assert!(facts.contains(part), "{facts}");
    }
}

#[test]
fn nothing_is_written_over_or_for_a_command_that_is_not_understood() {
    let tree = Tree::new(MAIN);
    let short = [&ARGS[..], &["--compiler-git-sha", "abc"]].concat();
    for args in [&ARGS[..4], &short] {
        let (status, error) = tree.run(args);
        assert_eq!(status, Some(2), "{error}");
        assert!(error.starts_with("E_ARGS"), "{error}");
        assert_eq!(tree.facts(), None);
    }
    fs::write(tree.0.join("facts.jsonl"), "mine").unwrap();
    let (status, error) = tree.run(&ARGS);
    assert_eq!(status, Some(2), "{error}");
    assert!(error.starts_with("E_OUTPUT"), "{error}");
    assert_eq!(tree.facts().as_deref(), Some("mine"));
}

/// The last statement of a closure was listed where the statement around the
/// closure begins, and a failure or a missing hit then named the wrong line.
#[test]
fn a_statement_of_a_closure_keeps_its_own_place() {
    let source = "fnc run(fnc(int) => int f): int { return f(1); }
pub fnc main(): int {
  let mut Array<int> all = [0];
  run(|n| -> {
    val twice = n * 2;
    return twice;
  });
  all.add(run(|n| -> {
    return n;
  }));
  return 42;
}
";
    let tree = Tree::new(source);
    let (status, error) = tree.run(&ARGS);
    assert_eq!(status, Some(0), "{error}");
    let facts = tree.facts().unwrap();
    let number = |row: &str, name: &str| {
        let rest = row.split(name).nth(1).unwrap();
        rest.split([',', '}']).next().unwrap().to_owned()
    };
    let places: Vec<_> = facts
        .lines()
        .filter(|row| row.starts_with(r#"{"kind":"site""#))
        .filter(|row| row.contains(r#""fn":"main/0""#))
        .map(|row| {
            let (line, column) = (number(row, r#""line":"#), number(row, r#""col":"#));
            format!("{line}:{column}")
        })
        .collect();
    assert_eq!(places, ["3:3", "4:3", "5:5", "6:5", "8:6", "9:5", "11:3"]);
}
