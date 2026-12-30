//! Standalone native Atto throughput probe. See docs/SHARDED_COUNTER.md.
use std::env;
use std::fmt::Write;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::Instant;

const UPDATES: u64 = 2_000_000;
const TRIALS: usize = 5;

fn compile(
    work: &Path,
    compiler: &Path,
    clang: &Path,
    runtime: &Path,
    workers: u64,
    mode: &str,
) -> PathBuf {
    let constructor = match mode {
        "single" => "new_int(1)".to_owned(),
        "fixed" => format!("new_int({workers})"),
        "automatic" => "automatic_int()".to_owned(),
        _ => unreachable!(),
    };
    let mut source = format!(
        "import module sharded_counter as c from \"atto.std/sharded_counter\";\n\
         pub async fnc main(): void {{\n  val count = c.{constructor};\n"
    );
    for i in 0..workers {
        writeln!(
            source,
            "  val Future<void> f{i} = cpu task {{
    for (let j = 0; j < {UPDATES}; j = j + 1) {{
      c.add_int(count, 1);
    }}
    return;
  }};"
        )
        .unwrap();
    }
    for i in 0..workers {
        writeln!(source, "  await f{i};").unwrap();
    }
    source.push_str("  stdio.stdout.write(c.value_int(count));\n  return;\n}\n");
    let file = work.join("guest.atto");
    let ir = work.join("guest.ll");
    let exe = work.join(format!("workers-{workers}-{mode}"));
    fs::write(&file, source).unwrap();
    let output = Command::new(compiler).arg(file).output().unwrap();
    assert!(
        output.status.success(),
        "{}",
        String::from_utf8_lossy(&output.stderr)
    );
    fs::write(&ir, output.stdout).unwrap();
    assert!(Command::new(clang)
        .args(["-Wno-override-module", "-O3", "-pthread"])
        .arg(ir)
        .arg(runtime)
        .arg("-o")
        .arg(&exe)
        .status()
        .unwrap()
        .success());
    exe
}

fn run(exe: &Path, workers: u64) -> f64 {
    let start = Instant::now();
    let result = Command::new(exe)
        .env("ATTO_COUNTER_WORKERS", workers.to_string())
        .output()
        .unwrap();
    let elapsed = start.elapsed().as_secs_f64();
    assert!(
        result.status.success(),
        "{}",
        String::from_utf8_lossy(&result.stderr)
    );
    assert_eq!(result.stdout, (workers * UPDATES).to_string().as_bytes());
    (workers * UPDATES) as f64 / elapsed / 1e6
}

struct Temp(PathBuf);
impl Drop for Temp {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

fn main() {
    let args: Vec<PathBuf> = env::args_os().skip(1).map(Into::into).collect();
    assert_eq!(args.len(), 3, "expected compiler, clang++, runtime archive");
    let path = env::temp_dir().join(format!("atto-counter-{}", std::process::id()));
    fs::create_dir(&path).unwrap();
    let work = Temp(path);
    println!(
        "workers single fixed automatic auto/single (median million updates/s, including startup)"
    );
    for workers in [1, 2, 4, 8] {
        let bins = ["single", "fixed", "automatic"]
            .map(|mode| compile(&work.0, &args[0], &args[1], &args[2], workers, mode));
        let mut times = [[0.0; TRIALS]; 3];
        for bin in &bins {
            run(bin, workers);
        }
        for trial in 0..TRIALS {
            for index in 0..bins.len() {
                let i = (trial + index) % bins.len();
                times[i][trial] = run(&bins[i], workers);
            }
        }
        let [single, fixed, automatic] = times.map(|mut samples| {
            samples.sort_by(f64::total_cmp);
            samples[TRIALS / 2]
        });
        println!(
            "{workers} {single:.2} {fixed:.2} {automatic:.2} {:.2}x",
            automatic / single
        );
    }
}
