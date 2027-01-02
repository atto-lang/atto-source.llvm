//! `pure fnc` in the native compiler: the body is checked, and a value
//! conditional may call it. Every accepted program is compiled, linked and run
//! at two optimization levels; every refused one must emit no IR.
use std::env;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Output};

/// Name, source, exit status of `main`.
const ACCEPTED: &[(&str, &str, i32)] = &[
    (
        "scalar_call_in_both_arms_and_condition",
        "pure fnc half_up(int x): int { return x + 1; }
         pure fnc is_big(int x): bool { return x > 10; }
         pub fnc main(): int { return is_big(41) ? half_up(41) : half_up(0); }",
        42,
    ),
    (
        // The spec lets a pure function write places it owns.
        "own_local_reassigned_inside_branches",
        "pure fnc clamp(int x): int {
           let out = x;
           if x > 42 then set out <- 42; else if x < 0 then set out <- 0; fi fi
           return out;
         }
         pub fnc main(): int { return true ? clamp(900) : clamp(1); }",
        42,
    ),
    (
        "recursion_on_fuel",
        "pure fnc sum(int fuel, int acc): int {
           if fuel < 1 then return acc; fi
           return true ? sum(fuel - 1, acc + fuel) : 0;
         }
         pub fnc main(): int { return sum(8, 6); }",
        42,
    ),
    (
        "pure_calls_a_later_pure",
        "pure fnc first(int x): int { return second(x) * 2; }
         pure fnc second(int x): int { return x + 1; }
         pub fnc main(): int { return first(20); }",
        42,
    ),
    (
        // The value arm's prefix becomes a compiler-made helper function.
        "value_arm_with_a_prefix",
        "pure fnc inc(int x): int { return x + 1; }
         pure fnc pick(int x): int {
           return if x > 0 then const int y = inc(x); inc(y) else 0 fi;
         }
         pub fnc main(): int { return pick(40); }",
        42,
    ),
    (
        "public_pure_and_overloads_by_arity",
        "pub pure fnc f(int x): int { return x; }
         pure fnc f(int x, int y): int { return f(x) + y; }
         pub fnc main(): int { return true ? f(40, 2) : 0; }",
        42,
    ),
    (
        // Nothing changes for functions the compiler proves pure by itself.
        "undeclared_but_proven",
        "fnc plain(int x): int { return x + 2; }
         pub fnc main(): int { return true ? plain(40) : 0; }",
        42,
    ),
    (
        "every_boolean_spelling",
        "pure fnc odd(bool a, bool b): bool { return (a xor b) ^^ Xor(a, false); }
         pure fnc all(bool a, bool b): bool { return (a and b) && And(a, b); }
         pure fnc any(bool a, bool b): bool { return (a or b) || Or(a, b); }
         pub fnc main(): int {
           return (odd(true, true) and all(true, true) and any(false, true)) ? 42 : 1;
         }",
        42,
    ),
    (
        "loop_over_own_locals",
        "pure fnc count(int x): int { let i = 0; while i < x { set i <- i + 1; } return i; }
         pub fnc main(): int { return true ? count(42) : 0; }",
        42,
    ),
    (
        "generic",
        "pure fnc id<T>(T x): T { return x; }
         pub fnc main(): int { return id<int>(42); }",
        42,
    ),
    (
        "plain_constructor",
        "define pub class P as
           pub final int value;
           pub constructor(int value) { self.value = value; }
         end
         pure fnc f(int x): int { val P p = new P(x); return p.value; }
         pub fnc main(): int { return f(42); }",
        42,
    ),
    (
        "imported",
        "import fnc inc from './honest_lib';
         pure fnc f(int x): int { return inc(x); }
         pub fnc main(): int { return true ? f(41) : 0; }",
        42,
    ),
    (
        "pure_is_still_a_name",
        "fnc twice(int pure): int { return pure * 2; }
         pub fnc main(): int { return twice(21); }",
        42,
    ),
];

/// Accepted, and must abort: purity does not promise success.
const TRAPS: &[(&str, &str)] = &[(
    "overflow_in_a_pure_function",
    "pure fnc past_max(int x): int { return 9223372036854775807 + x; }
     pub fnc main(): int { return true ? past_max(1) : 0; }",
)];

/// Name, source, text the diagnostic must contain. Where that is `E_PURE`, the
/// same source without `pure` must compile, so the keyword caused the refusal.
const REFUSED: &[(&str, &str, &str)] = &[
    (
        "prints",
        "pure fnc noisy(int x): int { stdio.println(x); return x; }
         pub fnc main(): int { return noisy(1); }",
        "E_PURE: pure fnc 'noisy'",
    ),
    (
        "calls_an_undeclared_function",
        "fnc plain(int x): int { return x; }
         pure fnc caller(int x): int { return plain(x); }
         pub fnc main(): int { return caller(1); }",
        "E_PURE: pure fnc 'caller'",
    ),
    (
        "effect_on_a_branch_that_never_runs",
        "fnc noisy(int x): int { stdio.println(x); return x; }
         pure fnc quiet(int x): int { if false then return noisy(x); fi return x; }
         pub fnc main(): int { return 0; }",
        "E_PURE: pure fnc 'quiet'",
    ),
    (
        "effect_in_a_local_initializer",
        "fnc noisy(int x): int { stdio.println(x); return x; }
         pure fnc quiet(int x): int { let y = x; set y <- noisy(y); return y; }
         pub fnc main(): int { return quiet(1); }",
        "E_PURE: pure fnc 'quiet'",
    ),
    (
        "effect_in_a_value_arm_prefix",
        "fnc noisy(int x): int { stdio.println(x); return x; }
         pure fnc quiet(int x): int {
           return if x > 0 then const int y = noisy(x); y else 0 fi;
         }
         pub fnc main(): int { return quiet(1); }",
        "E_",
    ),
    (
        "effect_in_a_loop",
        "pure fnc f(int x): int { let i = 0; while i < x { stdio.println(i); set i <- i + 1; } return i; }
         pub fnc main(): int { return f(1); }",
        "E_PURE: pure fnc 'f'",
    ),
    (
        "effect_in_a_generic",
        "pure fnc id<T>(T x): T { stdio.println(1); return x; }
         pub fnc main(): int { return id<int>(1); }",
        "E_PURE: pure fnc 'id'",
    ),
    (
        "deferred_effect",
        "fnc noisy(int x): int { stdio.println(x); return x; }
         pure fnc f(int x): int { defer noisy(x); return x; }
         pub fnc main(): int { return f(1); }",
        "E_PURE: pure fnc 'f'",
    ),
    (
        "using_clause",
        "pure fnc f(int x): int using io { return x; }
         pub fnc main(): int { return f(1); }",
        "E_UNSUPPORTED: pure fnc 'f'",
    ),
    (
        // Unsupported rather than impure: a constructor that does more than
        // fill in fields is refused as a whole, so no effect in it can get by.
        "constructor_with_statements",
        "define pub class P as
           pub final int value;
           pub let int n = 0;
           pub constructor(int value) {
             self.value = value;
             if value > 3 do self.n = 1; fi
           }
         end
         pure fnc f(int x): int { val P p = new P(x); return p.value; }
         pub fnc main(): int { return f(42); }",
        "E_PURE: pure fnc 'f'",
    ),
    (
        // The same rule.
        "constructor_with_an_argument_check",
        "define pub class P as
           pub final int value;
           pub constructor(int value) {
             if value < 1 do throw! new Error(\"bad\"); fi
             self.value = value;
           }
         end
         pure fnc f(int x): int { val P p = new P(x); return p.value; }
         pub fnc main(): int { return f(1); }",
        "E_PURE: pure fnc 'f'",
    ),
    (
        "imported_function_that_lies",
        "import fnc liar from './liar_lib';
         pub fnc main(): int { return liar(1); }",
        ".liar' cannot perform I/O",
    ),
    (
        "writes_a_borrowed_object",
        "define class Cell as
           pub let int value = 0;
         end
         pure fnc poke(mut Cell c): int { c.value = 1; return 1; }
         pub fnc main(): int { return 0; }",
        "E_PURE: pure fnc 'poke'",
    ),
    (
        "undeclared_impure_call_in_a_conditional",
        "fnc noisy(int x): int { stdio.println(x); return x; }
         pub fnc main(): int { return true ? noisy(1) : 0; }",
        "E_IF_EFFECT",
    ),
    (
        "assignment_still_refused_without_the_keyword",
        "fnc plain(int x): int { let y = x; set y <- y + 1; return y; }
         pub fnc main(): int { return true ? plain(41) : 0; }",
        "E_IF_EFFECT",
    ),
    (
        "method",
        "define class Cell as
           pub let int value = 0;
           pub pure fnc get(): int { return self.value; }
         end
         pub fnc main(): int { return 0; }",
        "oreslang-llvmc: ",
    ),
    ("async", "pure async fnc f(): int { return 1; } pub fnc main(): int { return 0; }", "after pure"),
    ("repeated", "pure pure fnc f(): int { return 1; } pub fnc main(): int { return 0; }", "after pure"),
];

/// Files the programs above import. `liar` claims to be pure and prints.
const MODULES: &[(&str, &str)] = &[
    ("honest_lib.atto", "pub pure fnc inc(int x): int { return x + 1; }"),
    ("liar_lib.atto", "pub pure fnc liar(int x): int { stdio.println(x); return x; }"),
];

struct Tools {
    compiler: PathBuf,
    clang: PathBuf,
    dir: PathBuf,
}

impl Tools {
    fn compile(&self, name: &str, source: &str) -> Output {
        let file = self.dir.join(format!("{name}.atto"));
        fs::write(&file, source).expect("write guest");
        Command::new(&self.compiler).arg(&file).output().expect("run compiler")
    }

    fn run(&self, name: &str, source: &str, level: &str) -> Output {
        let out = self.compile(name, source);
        assert!(out.status.success(), "{name}: {}", String::from_utf8_lossy(&out.stderr));
        let ir = self.dir.join(format!("{name}{level}.ll"));
        let exe = self.dir.join(format!("{name}{level}.bin"));
        fs::write(&ir, &out.stdout).expect("write IR");
        let link = Command::new(&self.clang)
            .args([level, "-Wno-override-module"])
            .arg(&ir)
            .arg("-o")
            .arg(&exe)
            .output()
            .expect("run clang");
        assert!(link.status.success(), "{name}: {}", String::from_utf8_lossy(&link.stderr));
        Command::new(&exe).output().expect("run guest")
    }
}

fn refuse(tools: &Tools, name: &str, source: &str, wanted: &str) {
    let out = tools.compile(name, source);
    let error = String::from_utf8_lossy(&out.stderr);
    assert!(!out.status.success(), "{name}: accepted");
    assert!(out.stdout.is_empty(), "{name}: refused but emitted IR");
    assert!(error.contains(wanted), "{name}: wanted {wanted:?}, got {error}");
    if wanted.starts_with("E_PURE") {
        let out = tools.compile(name, &source.replace("pure fnc", "fnc"));
        let error = String::from_utf8_lossy(&out.stderr);
        assert!(out.status.success(), "{name}: refused even without `pure`: {error}");
    }
}

fn main() {
    let args: Vec<_> = env::args_os().skip(1).collect();
    assert_eq!(args.len(), 2, "usage: native_pure_functions <oreslang-llvmc> <clang>");
    let dir = env::temp_dir().join(format!("atto-native-pure-{}", std::process::id()));
    fs::create_dir_all(&dir).expect("create work directory");
    let tools = Tools { compiler: Path::new(&args[0]).into(), clang: Path::new(&args[1]).into(), dir };
    for (name, source) in MODULES {
        fs::write(tools.dir.join(name), source).expect("write module");
    }
    for (name, source, status) in ACCEPTED {
        for level in ["-O0", "-O2"] {
            let ran = tools.run(name, source, level);
            assert_eq!(ran.status.code(), Some(*status), "{name} {level}");
        }
    }
    for (name, source) in TRAPS {
        for level in ["-O0", "-O2"] {
            // A trap ends the process with a signal, so there is no exit code.
            assert_eq!(tools.run(name, source, level).status.code(), None, "{name} {level}");
        }
    }
    for (name, source, wanted) in REFUSED {
        refuse(&tools, name, source, wanted);
    }
    fs::remove_dir_all(&tools.dir).expect("remove work directory");
    println!("{} accepted, {} trapping and {} refused programs passed", ACCEPTED.len(), TRAPS.len(), REFUSED.len());
}
