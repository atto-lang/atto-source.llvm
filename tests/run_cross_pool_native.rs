// Standalone native host-reference replay. Mutated headers exist only in a fresh scratch directory.
use std::{env, fs, os::unix::process::ExitStatusExt, path::Path, process::{Command, Output}};

fn run(dir: &Path, header: &str, test: &[u8], flags: &[&str]) -> Output {
    fs::create_dir(dir).expect("fresh scratch directory required");
    fs::write(dir.join("MultiPoolReservationLedgerV1.hpp"), header).unwrap();
    fs::write(dir.join("test.cpp"), test).unwrap();
    let compiler = env::var("CXX").unwrap_or_else(|_| "g++".into());
    let build = Command::new("timeout").args(["60s", compiler.as_str(), "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pthread"])
        .args(flags).args(["test.cpp", "-o", "test"]).current_dir(dir).output().unwrap();
    assert!(build.status.success(), "native build failed: {}", String::from_utf8_lossy(&build.stderr));
    let out = Command::new("timeout").args(["60s", "./test"]).current_dir(dir).output().unwrap();
    fs::remove_dir_all(dir).unwrap();
    out
}
fn main() {
    let a: Vec<_> = env::args_os().skip(1).collect();
    assert_eq!(a.len(), 3, "HEADER TEST FRESH_WORK_DIR");
    let header = fs::read_to_string(&a[0]).unwrap();
    let test = fs::read(&a[1]).unwrap();
    let root = Path::new(&a[2]);
    fs::create_dir(root).expect("fresh work directory required");
    let expected = b"CROSS_POOL_NATIVE_PASS cases=64000 accepted=10136 denied=53864 zero_admissions=3584\n";
    for (name, flags) in [
        ("O0", &["-O0"][..]),
        ("O2", &["-O2"][..]),
        ("san", &["-O1","-g","-fsanitize=address,undefined","-fno-sanitize-recover=all","-fno-pie","-no-pie"][..]),
    ] {
        let result = run(&root.join(name), &header, &test, flags);
        assert!(result.status.success() && result.stderr.is_empty(), "{name}: {:?}", result);
        assert_eq!(result.stdout.as_slice(), expected);
        println!("{name} {}", String::from_utf8_lossy(&result.stdout).trim_end());
    }
    for (name, old, new) in [
        ("omit-third-capacity","if (*request[i] > cap_[i] - used_[i]) return std::nullopt;","if (i != 2 && *request[i] > cap_[i] - used_[i]) return std::nullopt;"),
        ("empty-admit","if (!selected) return std::nullopt;","if (!selected && false) return std::nullopt;"),
        ("reject-zero","selected = true;","selected = selected || *request[i] != 0;"),
        ("phantom-charge","request[i].value_or(0)","request[i].value_or(1)"),
        ("occupied-slot","if (e.active || e.generation ==","if (e.generation =="),
        ("partial-debit","if (*request[i] > cap_[i] - used_[i]) return std::nullopt;","if (*request[i] > cap_[i] - used_[i]) { ++used_[0]; return std::nullopt; }"),
    ] {
        assert_eq!(header.matches(old).count(), 1, "{name}");
        let result = run(&root.join(name), &header.replacen(old,new,1), &test, &["-O2"]);
        // GNU timeout mirrors the child's signal; a timeout or compile failure is not evidence.
        assert_eq!(result.status.signal(), Some(6), "{name}: {:?}", result);
        println!("CROSS_POOL_NATIVE_MUTANT_DETECTED {name}");
    }
    fs::remove_dir(root).unwrap();
    println!("CROSS_POOL_NATIVE_MATRIX_PASS modes=3 cases=192000 mutants=6");
}
