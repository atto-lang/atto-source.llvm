//! Programs can import every file of the shared library (atto-common-source) as
//! `"atto.<layer>/<name>"`. The library's guest programs check what the files do.
#[path = "support/nominal_guest.rs"]
mod nominal_guest;
use nominal_guest::{compile, run};
use std::path::{Path, PathBuf};

/// Files that this compiler cannot compile yet.
const UNSUPPORTED: [&str; 2] = [
    // Units of measure exist only in the scalar compiler.
    "core/measure",
    // Reads the environment through a runtime function that is missing here.
    "std/env",
];

fn accepts(source: &str) {
    if let Err(error) = compile(source) {
        panic!("{error}\n{source}");
    }
}

fn refuses(source: &str, code: &str) {
    let error = compile(source).expect_err(source);
    assert!(error.contains(code), "{error}\n{source}");
}

/// The name in atto-common-source and the file here of each locked unit.
fn locked_units() -> Vec<(String, PathBuf)> {
    let root = Path::new(env!("CARGO_MANIFEST_DIR")).join("..");
    let lock = std::fs::read_to_string(root.join("vendor/atto-stdlib/lock.json")).expect("lock");
    let values = |field: &str| -> Vec<String> {
        let start = format!("\"{field}\": \"");
        lock.lines()
            .filter_map(|line| line.trim().strip_prefix(&start))
            .map(|rest| rest.trim_end_matches([',', '"']).to_owned())
            .collect()
    };
    let (sources, outputs) = (values("source"), values("output"));
    assert_eq!(sources.len(), outputs.len());
    let names = sources.iter().map(|source| {
        let unit = source.strip_prefix("stdlib/").expect("a stdlib file");
        unit.strip_suffix(".atto")
            .expect("an .atto file")
            .to_owned()
    });
    names
        .zip(outputs.iter().map(|file| root.join(file)))
        .collect()
}

fn module_name(source: &str) -> Option<&str> {
    source.lines().find_map(|line| {
        let line = line.strip_prefix("pub ").unwrap_or(line);
        let rest = line.strip_prefix("define ")?;
        let rest = rest.strip_prefix("pub ").unwrap_or(rest);
        rest.strip_prefix("module ")?.split_whitespace().next()
    })
}

#[test]
fn every_locked_file_can_be_imported() {
    let units = locked_units();
    assert!(units.len() > 150, "only {} files in the lock", units.len());
    let mut refused = Vec::new();
    for (unit, file) in &units {
        let source = std::fs::read_to_string(file).expect("library file");
        let last = unit.rsplit('/').next().expect("a name").replace('-', "_");
        let module = module_name(&source).unwrap_or(&last);
        let program = format!(
            "import module {module} as library from \"atto.{unit}\";\npub fnc main(): int {{ return 42; }}\n"
        );
        if let Err(why) = compile(&program) {
            refused.push((unit.clone(), why));
        }
    }
    let names: Vec<_> = refused.iter().map(|(unit, _)| unit.as_str()).collect();
    assert_eq!(names, UNSUPPORTED, "{refused:#?}");
}

#[test]
fn modules_functions_and_types_can_be_imported() {
    accepts(
        "import module map from \"atto.alloc/map\";\n\
         pub fnc main(): int { return 42; }\n",
    );
    accepts(
        "import fnc severity_name from \"atto.std/log\";\n\
         pub fnc main(): int { return severity_name(30) == \"INFO\" ? 42 : 1; }\n",
    );
    accepts(
        "import namespace log as rules from std.log;\n\
         pub fnc main(): int { return rules.enabled(40, 30) ? 42 : 1; }\n",
    );
}

/// A library name has dots, with or without quotes, for every kind of import.
#[test]
fn names_with_dots_can_be_imported() {
    let source = "import module deque from alloc.deque;\n\
         import module collection from \"core.collection\";\n\
         import module tcp_policy from core.net.tcp_policy;\n\
         import fnc severity_name from std.log;\n\
         fnc last(mut collection.Back<int> items): int { return items.pop_back().unwrap(); }\n\
         pub fnc main(): int {\n\
           let mut deque.Deque items = deque.new_deque(4);\n\
           items.push_back(42);\n\
           if severity_name(30) != \"INFO\"; do return 1; fi\n\
           return last(borrow! items);\n\
         }\n";
    assert_eq!(run(source), Some(42));
    for unit in ["core.missing", "\"core.missing\"", "core..num", "core"] {
        refuses(
            &format!("import module num from {unit};\npub fnc main(): int {{ return 42; }}\n"),
            "E_LI",
        );
    }
}

/// The bare name is the name of the file, whatever its module is called
/// (atto-spec language/static-imports-v2.md, 2.3). `task { }` needs no import.
#[test]
fn std_task_has_its_own_name() {
    for (import, name) in [
        ("import task from std.task;", "task"),
        ("import task from \"std.task\";", "task"),
        ("import namespace task from std.task;", "task"),
        ("import ns task from std.task;", "task"),
        ("import task as tasks from std.task;", "tasks"),
        ("import module task_api from std.task;", "task_api"),
        ("import module task_api from \"atto.std/task\";", "task_api"),
        ("import module task_api from alloc.task;", "task_api"),
    ] {
        accepts(&format!(
            "{import}\n\
             fnc admit(mut {name}.GroupPolicy group): bool {{ return group.try_admit(1); }}\n\
             pub susp fnc main(): int {{\n\
               let mut {name}.GroupPolicy group = {name}.group_policy(1, 2);\n\
               val t = task<int> {{ return {name}.remaining_slots(0, 42); }};\n\
               if !admit(borrow! group); do return 1; fi\n\
               if !{name}.can_admit(1, 2) do return 2; fi\n\
               return await t;\n\
             }}\n"
        ));
    }
    accepts(
        "import fnc can_admit from std.task;\n\
         pub fnc main(): int { return can_admit(0, 4) ? 42 : 1; }\n",
    );
    // Another file whose module has its own name.
    accepts(
        "import path_posix from std.path_posix;\n\
         pub fnc main(): int { return path_posix.separator_code() == 47 ? 42 : 1; }\n",
    );
    accepts(include_str!("../../tests/fixtures/std-task-v1/main.atto"));
}

/// Both names are the same file, so its class stays one type.
#[test]
fn std_task_and_alloc_task_are_one_file() {
    accepts(
        "import task from std.task;\n\
         import module task_api from alloc.task;\n\
         pub fnc main(): int {\n\
           let mut task_api.GroupPolicy group = task.group_policy(1, 2);\n\
           if group.try_admit(1) do return 42; fi\n\
           return 1;\n\
         }\n",
    );
}

#[test]
fn wrong_names_for_std_task_are_refused() {
    let main = "pub fnc main(): int { return task.can_admit(0, 4) ? 42 : 1; }";
    let other_name = "namespace selector does not match";
    for (import, code) in [
        ("", "unbound name task"),
        ("import task as tasks from std.task;", "unbound name task"),
        ("import tasks from std.task;", other_name),
        ("import task from std.tasks;", other_name),
    ] {
        refuses(&format!("{import}\n{main}\n"), code);
    }
    refuses(
        "import task from std.task;\npub fnc main(): int { return task.missing(0); }\n",
        "unknown imported member",
    );
}

/// `deque` implements an interface of `collection`, which the program imports too.
#[test]
fn a_type_that_arrives_twice_stays_one_type() {
    let source = "import module deque from \"atto.alloc/deque\";\n\
         import module collection from \"atto.core/collection\";\n\
         fnc last(mut collection.Back<int> items): int { return items.pop_back().unwrap(); }\n\
         pub fnc main(): int {\n\
           let mut deque.Deque items = deque.new_deque(4);\n\
           items.push_back(42);\n\
           return last(borrow! items);\n\
         }\n";
    assert_eq!(run(source), Some(42));
}

#[test]
fn unknown_files_and_names_are_refused() {
    for unit in [
        "atto.core/missing",
        "atto.alloc/../core/num",
        "ores.core/num",
        "atto.map",
    ] {
        refuses(
            &format!("import module num from \"{unit}\";\npub fnc main(): int {{ return 42; }}\n"),
            "E_LIBRARY_PROFILE_UNSUPPORTED",
        );
    }
    refuses(
        "import fnc missing from \"atto.std/log\";\npub fnc main(): int { return missing(); }\n",
        "missing",
    );
}
