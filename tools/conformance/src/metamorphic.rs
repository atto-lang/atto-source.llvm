//! Compiles and runs pairs of programs that must give the same result.
//!
//! The pairs use integer identities such as `(a + k) - k`. This checks observed
//! results, without trusting LLVM's optimizer. It proves nothing about actors,
//! borrowing or overflow.

use crate::args::{fill, template, Args};
use crate::{clip, hex, process, semantics, write_report, Result, Workspace};
use serde_json::json;
use sha2::{Digest, Sha256};
use std::path::Path;
use std::time::Duration;

/// SplitMix64: small, and the same on every platform.
struct Random(u64);

impl Random {
    fn below(&mut self, limit: u64) -> i64 {
        self.0 = self.0.wrapping_add(0x9e37_79b9_7f4a_7c15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
        ((z ^ (z >> 31)) % limit) as i64
    }
}

#[derive(Debug, PartialEq)]
struct Pair {
    left: String,
    right: String,
    result: i32,
}

fn pair(seed: u64, index: usize) -> Pair {
    let mut random = Random(seed.wrapping_add((index as u64).wrapping_mul(0x2545_f491_4f6c_dd1d)));
    let n = random.below(120);
    let k = 1 + random.below(30);
    let a = random.below(n as u64 + 1);
    let b = n - a;
    let forms = [
        format!("(({n} + {k}) - {k})"),
        format!("(({n} - {k}) + {k})"),
        format!("((1 * {n}) + (0 * {k}))"),
        format!("(-(-{n}) + 0)"),
        format!("(({a} + {b}) * 1)"),
        format!("((({a} + {b}) + {k}) - {k})"),
    ];
    let program = |form: usize| format!("pub fnc main(): int {{ return {}; }}\n", forms[form % forms.len()]);
    Pair { left: program(index), right: program(index + 3), result: n as i32 }
}

fn catalog(seed: u64, count: usize) -> (Vec<Pair>, String) {
    let pairs: Vec<Pair> = (0..count).map(|index| pair(seed, index)).collect();
    let mut hash = Sha256::new_with_prefix(b"atto-metamorphic-arithmetic-v2\0");
    for pair in &pairs {
        for part in [&pair.left, &pair.right, &pair.result.to_string()] {
            hash.update((part.len() as u64).to_be_bytes());
            hash.update(part);
        }
    }
    (pairs, hex(hash.finalize()))
}

fn execute(program: &str, argv: &[String], clang: &str, folder: &Path, limit: Duration) -> Result<i32> {
    let source = folder.join("program.ores");
    std::fs::write(&source, program).map_err(|e| e.to_string())?;
    let compiled = process::run(&fill(argv, &source.to_string_lossy()), folder, b"", limit);
    let code = compiled.finished()?;
    if code != 0 {
        return Err(format!("compiler failed: exit={code}; stderr={:?}", clip(&compiled.err(), 400)));
    }
    let program = semantics::link(clang, &compiled.stdout, folder, limit)?;
    let guest = process::run(&[program], folder, b"", limit);
    let code = guest.finished()?;
    if code < 0 || !guest.stdout.is_empty() || !guest.stderr.is_empty() {
        return Err(format!("unexpected output or end: exit={code} stdout={:?} stderr={:?}", guest.out(), guest.err()));
    }
    Ok(code)
}

fn check(pair: &Pair, argv: &[String], clang: &str, folder: &Path, limit: Duration) -> Result<()> {
    for program in [&pair.left, &pair.right] {
        let code = execute(program, argv, clang, folder, limit)?;
        if code != pair.result {
            return Err(format!("expected {}, got {code} from {program}", pair.result));
        }
    }
    Ok(())
}

pub fn main(raw: &[String]) -> Result<bool> {
    let args = Args::parse(raw, &["command", "clang", "count", "seed", "timeout", "report"], &["self-test"])?;
    let count = args.number("count", 32, 1, 512)? as usize;
    let seed = args.number("seed", 20_261_008, 0, u64::MAX)?;
    let limit = Duration::from_secs(args.number("timeout", 30, 1, 300)?);
    let (pairs, digest) = catalog(seed, count);
    if args.has("self-test") {
        if catalog(seed, count) != (pairs, digest.clone()) {
            return Err("the generator is not deterministic".into());
        }
        println!("GENERATOR_OK pairs={count} source_sha256={digest}");
        return Ok(true);
    }
    let argv = template(args.required("command")?)?;
    let argv = absolute(argv)?;
    let folder = Workspace::new("atto-metamorphic")?;
    let mut failures = Vec::new();
    for (index, pair) in pairs.iter().enumerate() {
        if let Err(error) = check(pair, &argv, args.get("clang").unwrap_or("clang"), &folder.0, limit) {
            eprintln!("FAIL pair={index}: {error}");
            failures.push(json!({"index": index, "error": clip(&error, 500)}));
        }
    }
    let passed = count - failures.len();
    let good = failures.is_empty();
    if let Some(path) = args.get("report") {
        write_report(path, &json!({"version": 2, "seed": seed, "pairs": count, "source_sha256": digest,
            "passed": passed, "failures": failures}))?;
    }
    println!("METAMORPHIC passed={passed}/{count} source_sha256={digest}");
    Ok(good)
}

/// The compiler runs in another folder, so a relative path to it must be resolved here.
pub fn absolute(mut argv: Vec<String>) -> Result<Vec<String>> {
    if argv[0].contains('/') {
        let path = std::fs::canonicalize(&argv[0]).map_err(|e| format!("{}: {e}", argv[0]))?;
        argv[0] = path.to_string_lossy().into_owned();
    }
    Ok(argv)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_seed_always_gives_the_same_pairs() {
        assert_eq!(catalog(20_261_008, 32), catalog(20_261_008, 32));
        assert_ne!(catalog(20_261_008, 32).1, catalog(20_261_009, 32).1);
    }

    /// Evaluates the forms above, to check the expected results independently.
    fn evaluate(text: &str) -> i64 {
        fn term(text: &[u8], at: &mut usize) -> i64 {
            match text[*at] {
                b'(' => {
                    *at += 1;
                    let mut value = term(text, at);
                    while text[*at] != b')' {
                        let sign = text[*at + 1];
                        *at += 3;
                        let next = term(text, at);
                        value = match sign { b'+' => value + next, b'-' => value - next, _ => value * next };
                    }
                    *at += 1;
                    value
                }
                b'-' => {
                    *at += 1;
                    -term(text, at)
                }
                _ => {
                    let start = *at;
                    while text[*at].is_ascii_digit() { *at += 1; }
                    std::str::from_utf8(&text[start..*at]).unwrap().parse().unwrap()
                }
            }
        }
        term(text.as_bytes(), &mut 0)
    }

    #[test]
    fn the_two_programs_differ_and_have_the_expected_result() {
        for seed in [0, 1, 31, 20_261_008] {
            for index in 0..128 {
                let pair = pair(seed, index);
                assert_ne!(pair.left, pair.right);
                assert!((0..120).contains(&pair.result));
                for program in [&pair.left, &pair.right] {
                    let form = program.strip_prefix("pub fnc main(): int { return ").unwrap();
                    assert_eq!(evaluate(form.strip_suffix("; }\n").unwrap()), i64::from(pair.result), "{program}");
                }
            }
        }
    }

    #[test]
    fn a_missing_or_failing_compiler_is_a_failure() {
        let folder = Workspace::new("atto-metamorphic-test").unwrap();
        for compiler in ["/definitely/missing", "false", "true"] {
            let argv = [compiler.to_string(), "{source}".into()];
            assert!(execute("", &argv, "clang", &folder.0, Duration::from_secs(5)).is_err(), "{compiler}");
        }
    }
}
