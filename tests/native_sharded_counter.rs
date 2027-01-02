//! Compile the shared fixtures with the normal loader and link real CPU workers.
use std::{
    env, fs,
    path::{Path, PathBuf},
    process::{Command, Output},
};

struct Harness {
    compiler: PathBuf,
    clang: PathBuf,
    runtime: PathBuf,
    work: PathBuf,
}

impl Drop for Harness {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.work);
    }
}

fn success(output: Output) -> Vec<u8> {
    assert!(
        output.status.success(),
        "{:?}: {}",
        output.status,
        String::from_utf8_lossy(&output.stderr)
    );
    output.stdout
}

impl Harness {
    fn compile(&self, source: &Path) -> String {
        let checked = self.invoke(source, &["--check"]);
        assert!(success(checked).is_empty());
        String::from_utf8(success(self.invoke(source, &[]))).unwrap()
    }

    fn invoke(&self, source: &Path, flags: &[&str]) -> Output {
        Command::new(&self.compiler)
            .args(flags)
            .arg(source)
            .output()
            .unwrap()
    }

    fn execute(&self, ir: &str, opt: &str) -> Output {
        Self::with_workers(&self.link(ir, opt), 2)
    }

    fn link(&self, ir: &str, opt: &str) -> PathBuf {
        let file = self.work.join("guest.ll");
        let bin = self.work.join("guest");
        fs::write(&file, ir).unwrap();
        success(
            Command::new(&self.clang)
                .args(["-Wno-override-module", opt])
                .arg(file)
                .arg(&self.runtime)
                .args(["-pthread", "-o"])
                .arg(&bin)
                .output()
                .unwrap(),
        );
        bin
    }

    fn with_workers(bin: &Path, workers: usize) -> Output {
        Command::new(bin)
            .env("ATTO_COUNTER_WORKERS", workers.to_string())
            .output()
            .unwrap()
    }

    fn guest(&self, source: &Path, expected: &str, hosted: bool) {
        let ir = self.compile(source);
        if hosted {
            assert!(ir.contains("define internal i64 @sharded_counter.value_int"));
            assert!(ir
                .lines()
                .any(|l| l.contains("call i64 @__ores_module_") && l.contains(".wrapping_add(")));
            assert!(ir.contains("call i64 @atto_counter_load_shard_i64"));
            if source.ends_with("tasks.atto") {
                // The two tasks borrow one handle. Its owner must release it
                // exactly once, after both joins and the last guest reduction.
                let join = "call void @atto_counter_join(";
                let drop = "call void @atto_counter_drop_i64(";
                assert_eq!(ir.matches(join).count(), 2);
                assert_eq!(ir.matches(drop).count(), 1);
                let read = ir.rfind("call i64 @sharded_counter.value_int(").unwrap();
                assert!(ir.rfind(join).unwrap() < read);
                assert!(read < ir.find(drop).unwrap());
            }
        }
        for level in ["-O0", "-O2"] {
            assert_eq!(
                success(self.execute(&ir, level)),
                expected.as_bytes(),
                "{source:?} {level}"
            );
        }
    }

    fn reject(&self, path: &Path, flags: &[&str], reason: &str) {
        let out = self.invoke(path, flags);
        let err = String::from_utf8_lossy(&out.stderr);
        assert!(
            out.status.code().is_some_and(|v| v > 0)
                && out.stdout.is_empty()
                && err.contains(reason),
            "{path:?} {flags:?}: expected {reason}: {err}"
        );
    }

    fn program(&self, body: &str) -> PathBuf {
        let file = self.work.join("case.atto");
        fs::write(
            &file,
            format!(
                "import module sharded_counter as c from \"atto.std/sharded_counter\";\n\
            pub async fnc main(): void {{ val count = c.automatic_int(); {body} return; }}"
            ),
        )
        .unwrap();
        file
    }
}

fn main() {
    let args: Vec<_> = env::args_os().skip(1).map(PathBuf::from).collect();
    let [compiler, clang, runtime, cases]: [PathBuf; 4] = args.try_into().unwrap();
    let work = env::temp_dir().join(format!("atto-counter-test-{}", std::process::id()));
    fs::create_dir(&work).unwrap();
    let h = Harness {
        compiler,
        clang,
        runtime,
        work,
    };
    h.guest(
        &h.program("val x = c.automatic_float(); stdio.stdout.write(c.value_float(x));"),
        "0.0",
        true,
    );
    h.guest(&h.program("c.add_int(count, 9223372036854775807); c.add_int(count, 1); stdio.stdout.write(c.value_int(count));"),"-9223372036854775808",true);
    h.guest(
        &cases.join("atto_libraries/core_counter_math.atto"),
        "",
        false,
    );
    let cases = cases.join("sharded-counter");
    for (file, want) in [
        ("tasks.atto", "0|8042|3.75"),
        ("resize.atto", "24000|8|1.5"),
        ("growth.atto", "7|7|18|8"),
        (
            "u64.atto",
            "18446744073709551615|0|9223372036854775808|0|12000|8",
        ),
        ("unsigned.atto", "4294967295|4294967295|0|2147483648|0"),
        ("worker_slots.atto", "3|7|11|21|4"),
    ] {
        h.guest(&cases.join(file), want, true);
    }
    // Two tasks on a single carrier share slot one, even with four shards.
    let slots = h.compile(&cases.join("worker_slots.atto"));
    let slot_binary = h.link(&slots, "-O2");
    assert_eq!(success(Harness::with_workers(&slot_binary, 1)), b"3|18|0|21|4");
    let auto = h.compile(&h.program(
        "val Future<void> f = cpu task { c.add_int(count, 4); return; };
         await f; stdio.stdout.write(count.retained_shards());
         stdio.stdout.write(count.load_shard(1));",
    ));
    // Worker count is a runtime setting. Exercise all widths on one binary.
    let binary = h.link(&auto, "-O2");
    for workers in [1, 2, 8, 32] {
        let out = success(Harness::with_workers(&binary, workers));
        assert_eq!(out, format!("{}4", workers + 1).as_bytes());
    }
    for workers in [0, 33] {
        let out = Harness::with_workers(&binary, workers);
        assert_eq!(out.status.code(), Some(1));
        assert!(String::from_utf8_lossy(&out.stderr).contains("invalid ATTO_COUNTER_WORKERS"));
    }
    h.reject(
        &cases.join("neg_counter_delta.atto"),
        &[],
        "argument type mismatch",
    );
    h.reject(
        &cases.join("neg_counter_width.atto"),
        &[],
        "invalid counter parallelism",
    );
    h.reject(
        &cases.join("neg_u64_delta.atto"),
        &[],
        "argument type mismatch",
    );
    h.reject(
        &cases.join("neg_u64_overflow.atto"),
        &[],
        "invalid u64 literal",
    );
    let tasks = cases.join("tasks.atto");
    h.reject(
        &tasks,
        &["--target=wasm32", "--library-profile=core"],
        "requires a hosted target",
    );
    h.reject(&tasks, &["--tree-shake"], "ordinary hosted AOT");
    h.reject(&tasks, &["--strict-aot"], "strict-aot profile requires");
    h.reject(
        &cases.join("worker_slots.atto"),
        &["--verify=strict"],
        "E_VERIFY_UNSUPPORTED",
    );
    let task = "val Future<void> f = cpu task { c.add_int(count, 1); return; };";
    h.reject(&h.program(task), &[], "must be awaited");
    h.reject(
        &h.program(&format!("{task} await f; await f;")),
        &[],
        "live task exactly once",
    );
    for (body,reason) in [
        ("val delta = 3; val Future<void> f = cpu task { c.add_int(count, delta); return; }; await f;", "capture one immutable counter"),
        ("val other = c.automatic_int(); val Future<void> f = cpu task { c.add_int(count, 1); c.add_int(other, 2); return; }; await f;", "capture one immutable counter"),
        ("count.add(1u64);","argument type mismatch"),
        ("val n = c.automatic_u64(); n.add(-1u64);","invalid u64 literal"),
        ("c.add_float(count, 1.0);","argument type mismatch"),
        ("val wrong: ShardedCounter<float> = c.new_int(1);","argument type mismatch"),
        ("let a = c.new_int(1);","top-level val"),
        ("val a: void = c.new_int(1);","argument type mismatch"),
        ("val n = c.automatic_int(); n.add(1.0);","argument type mismatch"),
        ("if true then val a = c.new_int(1); fi","top-level val"),
        ("val a = c.new_int(4294967296);","invalid counter parallelism"),
    ] {
        h.reject(&h.program(body),&[],reason);
    }
    for (body, reason) in [
        (
            "val width = 4097; val bad = c.new_int(width);",
            "invalid counter parallelism",
        ),
        (
            "stdio.stdout.write(count.load_shard(-1));",
            "shard index out of bounds",
        ),
        (
            "stdio.stdout.write(count.load_shard(count.retained_shards()));",
            "shard index out of bounds",
        ),
    ] {
        let out = h.execute(&h.compile(&h.program(body)), "-O2");
        assert_eq!(out.status.code(), Some(1));
        assert!(out.stdout.is_empty() && String::from_utf8_lossy(&out.stderr).contains(reason));
    }
}
