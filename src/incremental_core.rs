//! Bounded, process-local exact-source reuse for the freestanding LLVM IR lane.
//! No disk cache, arbitrary imported IR, external linker state, or guest authority.
//! The current immutable compiler binary is the installation boundary. Native
//! object generation and linking remain separate and are never cached here.
use crate::{compile_ir_with_profile, LibraryProfile};

const MAX_RETAINED: usize = 4 * 1024 * 1024;

#[derive(Debug)]
pub struct CoreIrSession {
    prior: Option<(String, String)>,
    budget: usize,
}

impl Default for CoreIrSession {
    fn default() -> Self {
        Self { prior: None, budget: MAX_RETAINED }
    }
}

#[derive(Debug, PartialEq, Eq)]
pub struct Build {
    pub ir: String,
    pub reused: bool,
    pub retained: bool,
}

impl CoreIrSession {
    /// Explicit retained source/IR payload budget; zero disables retention.
    /// Returned IR and compiler temporary allocations are not included.
    pub fn with_byte_budget(budget: usize) -> Result<Self, String> {
        if budget > MAX_RETAINED {
            return Err("E_INCREMENTAL_BUDGET: maximum 4 MiB".into());
        }
        Ok(Self { prior: None, budget })
    }

    pub fn retained_bytes(&self) -> usize {
        self.prior.as_ref().map_or(0, |(source, ir)| source.len() + ir.len())
    }

    pub fn build(&mut self, source: &str, cold: bool) -> Result<Build, String> {
        // Do not key by digest alone. Equality of source bytes is exact.
        if !cold {
            if let Some((previous, ir)) = &self.prior {
                if previous == source {
                    return Ok(Build { ir: ir.clone(), reused: true, retained: true });
                }
            }
        }
        // The full current compiler owns admission on every miss, with the
        // fixed freestanding profile and no optional effect profile.
        let ir = compile_ir_with_profile(source, LibraryProfile::FreestandingCore)?;
        let retained = source.len() <= self.budget && ir.len() <= self.budget - source.len();
        if retained {
            self.prior = Some((source.to_owned(), ir.clone()));
        } else {
            self.prior = None;
        }
        Ok(Build { ir, reused: false, retained })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const A: &str = "pub fnc main(): int { return 42; }";
    const B: &str = "pub fnc main(): int { return 43; }";

    #[test]
    fn exact_source_and_failed_edit_rollback() {
        let mut s = CoreIrSession::default();
        let a = s.build(A, false).unwrap();
        assert!(!a.reused && a.retained);
        assert_eq!(a.ir, compile_ir_with_profile(A, LibraryProfile::FreestandingCore).unwrap());
        assert!(s.build(A, false).unwrap().reused);
        for invalid in ["pub fnc main(): int { return missing; }",
                        "import module host from \"std.file\"; pub fnc main(): int { return 42; }",
                        "pub fnc main(): int { return \"bad\"; }"] {
            assert_eq!(s.build(invalid, false).unwrap_err(),
                       compile_ir_with_profile(invalid, LibraryProfile::FreestandingCore).unwrap_err());
            assert_eq!(s.build(A, false).unwrap().ir, a.ir);
            assert!(s.build(A, false).unwrap().reused);
        }
        let b = s.build(B, false).unwrap();
        assert!(!b.reused);
        assert_ne!(a.ir, b.ir);
        assert_eq!(b.ir, s.build(B, true).unwrap().ir);
        assert!(s.build(B, false).unwrap().reused);
        assert!(!s.build(A, false).unwrap().reused);
    }

    #[test]
    fn cold_rejection_and_returned_ir_are_isolated() {
        let mut s = CoreIrSession::default();
        let expected = s.build(A, false).unwrap().ir;
        let mut returned = s.build(A, false).unwrap();
        assert!(returned.reused);
        returned.ir.clear();
        let bad = "pub fnc main(): int { return missing; }";
        assert_eq!(s.build(bad, true).unwrap_err(),
                   compile_ir_with_profile(bad, LibraryProfile::FreestandingCore).unwrap_err());
        let recovered = s.build(A, false).unwrap();
        assert!(recovered.reused && recovered.retained);
        assert_eq!(recovered.ir, expected);
        let cold = s.build(A, true).unwrap();
        assert!(!cold.reused && cold.retained);
        assert_eq!(cold.ir, expected);
    }

    #[test]
    fn cached_ir_executes_native_clang_guest() {
        use std::{fs, io::Write, process::{Command, Stdio}};
        let path = std::env::temp_dir().join(format!("atto-core-ir-test-{}", std::process::id()));
        // One test owns the directory; refuse an existing directory.
        fs::create_dir(&path).unwrap();
        struct Cleanup(std::path::PathBuf);
        impl Drop for Cleanup { fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); } }
        let _cleanup = Cleanup(path.clone());
        let mut s = CoreIrSession::default();
        for (i,(source,expected)) in [(A,42),(B,43)].into_iter().enumerate() {
            let cold = s.build(source, true).unwrap();
            let warm = s.build(source, false).unwrap();
            assert!(warm.reused);
            assert_eq!(cold.ir,warm.ir);
            let binary = path.join(format!("guest-{i}"));
            let mut clang = Command::new("clang").args(["-x","ir","-","-o"])
                .arg(&binary).stdin(Stdio::piped()).spawn().unwrap();
            clang.stdin.take().unwrap().write_all(warm.ir.as_bytes()).unwrap();
            assert!(clang.wait().unwrap().success());
            assert_eq!(Command::new(&binary).status().unwrap().code(),Some(expected));
            println!("LLVM_INCREMENTAL_CORE_GUEST|result={expected}");
        }
    }

    #[test]
    fn bounded_history_matches_fresh_compiler_and_retention_oracle() {
        let sources = [A, B, "pub fnc main(): int { return missing; }",
            "pub fnc main(): int { return 42 + 0; }"];
        let fresh: Vec<_> = sources.iter().map(|src|
            compile_ir_with_profile(src, LibraryProfile::FreestandingCore)).collect();
        assert!(fresh[0].is_ok() && fresh[1].is_ok() && fresh[2].is_err() && fresh[3].is_ok());
        let (mut histories, mut steps, mut hits, mut rejected) = (0,0,0,0);
        // Eight requests (four source revisions times warm/cold) per step.
        // Independent oracle stores the last successful source index only.
        for history in 0..512usize {
            let mut session = CoreIrSession::default();
            let mut prior = None;
            let mut sequence = history;
            for _ in 0..3 {
                let request = sequence % 8;
                sequence /= 8;
                let index = request / 2;
                let cold = request % 2 == 1;
                let result = session.build(sources[index], cold);
                match &fresh[index] {
                    Ok(expected) => {
                        let build = result.unwrap();
                        assert_eq!(&build.ir, expected);
                        assert_eq!(build.reused, !cold && prior == Some(index));
                        assert!(build.retained);
                        hits += usize::from(build.reused);
                        prior = Some(index);
                    }
                    Err(expected) => {
                        assert_eq!(&result.unwrap_err(), expected);
                        rejected += 1;
                    }
                }
                steps += 1;
            }
            histories += 1;
        }
        assert_eq!((histories, steps, rejected), (512, 1536, 384));
        assert!(hits > 0);
        println!("LLVM_CORE_HISTORY histories={histories} steps={steps} hits={hits} rejected={rejected}");
    }

    #[test]
    fn explicit_retention_budget_matches_clean_ir_and_preserves_failure() {
        let clean = compile_ir_with_profile(A, LibraryProfile::FreestandingCore).unwrap();
        let cost = A.len() + clean.len();
        assert!(cost > 1 && cost < MAX_RETAINED);
        for budget in [0, cost - 1, cost, MAX_RETAINED] {
            let mut s = CoreIrSession::with_byte_budget(budget).unwrap();
            let first = s.build(A, false).unwrap();
            assert_eq!(first.ir, clean);
            assert!(!first.reused);
            assert_eq!(first.retained, budget >= cost);
            assert_eq!(s.retained_bytes(), if budget >= cost { cost } else { 0 });
            let bad = "pub fnc main(): int { return missing; }";
            let want = compile_ir_with_profile(bad, LibraryProfile::FreestandingCore).unwrap_err();
            for cold in [false, true] {
                assert_eq!(s.build(bad, cold).unwrap_err(), want);
                let next = s.build(A, false).unwrap();
                assert_eq!(next.ir, clean);
                assert_eq!(next.reused, budget >= cost);
                assert!(s.retained_bytes() <= budget);
            }
            assert!(!s.build(A, true).unwrap().reused);
            assert_eq!(s.retained_bytes(), if budget >= cost { cost } else { 0 });
        }
        assert!(CoreIrSession::with_byte_budget(MAX_RETAINED + 1).is_err());
        println!("LLVM_CORE_BUDGET_PASS exact={} lanes=4", cost);
    }
}
