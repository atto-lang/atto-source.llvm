//! Runs real .atto actor ownership programs through the native LLVM compiler.
//!
//! This is compiler-backed evidence that actors keep separate heaps. It is not
//! a hostile-tenant sandbox. Every input is compared byte for byte afterwards.
use std::fs::{self, File};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const RUNTIME_FILES: &[&str] = &[
    "ActorOwnedI64Heap.c",
    "NativeActorScheduler.c",
    "NativeOresVM.c",
    "NativeActorFuture.c",
    "SourceActorBootstrap.c",
    "NativeExecutionContextStore.c",
    "NativeContinuationStore.c",
    "NativeAwaitTraceBridge.c",
    "NativeLogicalTrace.c",
    "NativeActorLogicalFramesV1.c",
];
const TWO_HEAPS: &str = "atto-actor-two-owned-heaps.atto";
const MOVE_SEND: &str = "atto-actor-move-send.atto";
/// Program, then the messages each of its actors must accept.
const POSITIVE: &[(&str, &[i64])] = &[(TWO_HEAPS, &[4, 4]), (MOVE_SEND, &[2])];
const NEGATIVE: &[(&str, &str)] = &[
    ("atto-actor-after-take-reject.atto", "use of explicitly moved int"),
    ("atto-actor-borrow-send-reject.atto", "borrowed reference may only be passed"),
];
const RECEIPT: &str = "SOURCE_ACTOR_SPAWN_STOP_VERIFIED";
const FIELDS: [&str; 10] = [
    "constructor_on_worker", "released", "ready", "accepted", "processed",
    "abandoned", "last", "successful", "failed", "failure_code",
];
const LIMIT: Duration = Duration::from_secs(90);

type Result<T> = std::result::Result<T, String>;

fn ensure(ok: bool, message: impl FnOnce() -> String) -> Result<()> {
    if ok { Ok(()) } else { Err(message()) }
}

struct Options { compiler: PathBuf, clang: PathBuf, auditor: PathBuf, root: PathBuf, sanitize: bool }

fn options() -> Result<Options> {
    let (mut compiler, mut clang, mut auditor, mut root, mut sanitize) = (None, None, None, None, false);
    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        if arg == "--sanitize" { sanitize = true; continue; }
        let slot = match arg.as_str() {
            "--compiler" => &mut compiler,
            "--clang" => &mut clang,
            "--auditor" => &mut auditor,
            "--root" => &mut root,
            _ => return Err(format!("unknown argument: {arg}")),
        };
        let value = args.next().ok_or_else(|| format!("{arg}: missing value"))?;
        if slot.replace(PathBuf::from(value)).is_some() { return Err(format!("duplicate argument: {arg}")); }
    }
    Ok(Options {
        compiler: compiler.ok_or("missing --compiler")?,
        clang: clang.ok_or("missing --clang")?,
        auditor: auditor.ok_or("missing --auditor")?,
        root: root.ok_or("missing --root")?,
        sanitize,
    })
}

struct Scratch(PathBuf);
impl Scratch {
    fn new() -> Result<Self> {
        let nanos = SystemTime::now().duration_since(UNIX_EPOCH).map_err(|e| e.to_string())?.as_nanos();
        let path = std::env::temp_dir().join(format!("atto-actor-isolation-{}-{nanos}", std::process::id()));
        fs::create_dir(&path).map_err(|e| format!("{}: {e}", path.display()))?;
        Ok(Self(path))
    }
}
impl Drop for Scratch {
    fn drop(&mut self) { let _ = fs::remove_dir_all(&self.0); }
}

struct Ran { code: Option<i32>, out: String, err: String }

/// Output goes to files, so a full pipe cannot stall the program under test.
fn execute(scratch: &Scratch, command: &mut Command) -> Result<Ran> {
    let (out, err) = (scratch.0.join("stdout"), scratch.0.join("stderr"));
    let create = |path: &Path| File::create(path).map_err(|e| format!("{}: {e}", path.display()));
    let mut child = command.stdin(Stdio::null()).stdout(create(&out)?).stderr(create(&err)?)
        .spawn().map_err(|e| format!("{command:?}: {e}"))?;
    let started = Instant::now();
    let status = loop {
        if let Some(status) = child.try_wait().map_err(|e| e.to_string())? { break status; }
        if started.elapsed() > LIMIT {
            let _ = child.kill();
            let _ = child.wait();
            return Err(format!("{command:?}: still running after {} s", LIMIT.as_secs()));
        }
        thread::sleep(Duration::from_millis(5));
    };
    Ok(Ran { code: status.code(), out: text(&out)?, err: text(&err)? })
}

fn read(path: &Path) -> Result<Vec<u8>> { fs::read(path).map_err(|e| format!("{}: {e}", path.display())) }
fn text(path: &Path) -> Result<String> {
    String::from_utf8(read(path)?).map_err(|e| format!("{}: {e}", path.display()))
}

fn sha256(scratch: &Scratch, path: &Path) -> Result<String> {
    let ran = execute(scratch, Command::new("sha256sum").arg(path))?;
    let digest = ran.out.split_whitespace().next().unwrap_or("").trim_start_matches('\\').to_string();
    ensure(ran.code == Some(0) && digest.len() == 64 && digest.bytes().all(|b| b.is_ascii_hexdigit()),
        || format!("sha256sum {}: {}", path.display(), ran.err))?;
    Ok(digest)
}

/// Every source byte used by the run, so a change during the run is noticed.
struct Inputs(Vec<(PathBuf, Vec<u8>)>);
impl Inputs {
    fn pin(paths: Vec<PathBuf>) -> Result<Self> {
        let mut pinned = Vec::new();
        for path in paths {
            let kind = fs::symlink_metadata(&path).map_err(|e| format!("{}: {e}", path.display()))?;
            ensure(kind.is_file(), || format!("{}: must be a regular file, not a symlink", path.display()))?;
            let bytes = read(&path)?;
            pinned.push((path, bytes));
        }
        Ok(Self(pinned))
    }
    fn unchanged(&self) -> Result<()> {
        for (path, bytes) in &self.0 {
            ensure(read(path)? == *bytes, || format!("{}: changed during the run", path.display()))?;
        }
        Ok(())
    }
}

/// The receipt one actor prints when it stops, with its values in FIELDS order.
fn receipt(line: &str) -> Result<[i64; 10]> {
    let mut parts = line.split_whitespace();
    ensure(parts.next() == Some(RECEIPT), || format!("not a receipt: {line}"))?;
    let mut found = [None; 10];
    for part in parts {
        let (key, number) = part.split_once('=').ok_or_else(|| format!("bad receipt field {part}"))?;
        let at = FIELDS.iter().position(|f| *f == key).ok_or_else(|| format!("unknown receipt field {part}"))?;
        let value = number.parse::<i64>().map_err(|_| format!("bad receipt number {part}"))?;
        ensure(found[at].replace(value).is_none(), || format!("repeated receipt field {part}"))?;
    }
    let mut all = [0; 10];
    for (at, value) in found.iter().enumerate() {
        all[at] = value.ok_or_else(|| format!("receipt lacks {}: {line}", FIELDS[at]))?;
    }
    let [constructed, released, ready, accepted, processed, abandoned, last, successful, failed, code] = all;
    ensure(released == 1 && failed == 0 && code == 0 && successful == processed
        && (0..=1).contains(&constructed) && (0..=1).contains(&ready)
        && (constructed == 1 || (ready == 0 && processed == 0 && last == 0))
        && (0..=accepted).contains(&processed) && abandoned == accepted - processed,
        || format!("inconsistent receipt: {line}"))?;
    Ok(all)
}

/// The last value an actor must hold after `processed` of its own messages.
fn last_for(name: &str, actor: usize, processed: i64) -> i64 {
    if name == TWO_HEAPS {
        let first = if actor == 0 { 1 } else { 5 };
        return (first..first + processed).fold(0, |total, n| 2 * (total + n));
    }
    (1..=processed).sum()
}

/// Two owned values need two checked allocations and two releases on the normal path.
fn owned_heap_ir(ir: &str) -> Result<()> {
    let allocations = ir.matches("call i32 @ores_actor_i64_heap_scoped_try_new(").count();
    ensure(allocations == 2, || format!("expected 2 checked owned allocations, found {allocations}"))?;
    ensure(!ir.contains("@ores_actor_i64_heap_scoped_new("), || "unchecked owned allocation".into())?;
    // Panic exits return early and carry their own releases; the guest panic gate checks those.
    let releases: usize = ir.split("\n\n")
        .filter(|block| !block.contains("call void @oreslang_source_actor_panic()"))
        .map(|block| block.matches("call void @ores_actor_i64_heap_scoped_drop(").count()).sum();
    ensure(releases == 2, || format!("expected 2 owned releases on the normal path, found {releases}"))
}

fn run() -> Result<()> {
    let opts = options()?;
    let root = opts.root.canonicalize().map_err(|e| format!("{}: {e}", opts.root.display()))?;
    let (fixtures, runtime) = (root.join("tests/fixtures"), root.join("src/main/cpp/oreslang/runtime"));
    ensure(opts.compiler.file_name().is_some_and(|n| n == "oreslang-llvmc"),
        || "not the source-owned compiler".into())?;
    let names = NEGATIVE.iter().map(|c| c.0).chain(POSITIVE.iter().map(|c| c.0));
    let inputs = Inputs::pin(std::iter::once(opts.compiler.clone())
        .chain(RUNTIME_FILES.iter().map(|f| runtime.join(f)))
        .chain(names.map(|n| fixtures.join(n))).collect())?;
    let compiler = opts.compiler.canonicalize().map_err(|e| e.to_string())?;
    let scratch = Scratch::new()?;
    let profile = if opts.sanitize { "asan_ubsan" } else { "native" };

    for (name, expected) in NEGATIVE {
        let source = fixtures.join(name);
        let ran = execute(&scratch, Command::new(&compiler).arg(&source))?;
        ensure(ran.code.is_some_and(|c| c != 0), || format!("{name}: not refused, exit {:?}", ran.code))?;
        ensure(ran.err.contains(expected), || format!("{name}: expected '{expected}', got: {}", ran.err))?;
        ensure(ran.out.trim().is_empty(), || format!("{name}: compiler emitted IR on rejection"))?;
        println!("ATTO_ACTOR_REJECT|case={name}|source_sha256={}|guest_executed=false|ir_emitted=false",
            sha256(&scratch, &source)?);
    }
    inputs.unchanged()?;

    for (name, accepted) in POSITIVE {
        let source = fixtures.join(name);
        let mut compile = Command::new(&compiler);
        if *name == TWO_HEAPS { compile.arg("--experimental-owned-int"); }
        let generated = execute(&scratch, compile.arg(&source))?;
        ensure(generated.code == Some(0) && generated.out.starts_with("; ModuleID"),
            || format!("{name}: compiler exit {:?}: {}", generated.code, generated.err))?;
        let ir = &generated.out;
        for symbol in ["oreslang_source_actor_spawn", "oreslang_source_actor_send", "oreslang_source_actor_stop"] {
            ensure(ir.lines().any(|l| l.contains("call ") && l.contains(symbol)),
                || format!("{name}: no call to {symbol}"))?;
        }
        if *name == TWO_HEAPS { owned_heap_ir(ir).map_err(|e| format!("{name}: {e}"))?; }

        let (ir_path, binary) = (scratch.0.join("guest.ll"), scratch.0.join("guest"));
        fs::write(&ir_path, ir).map_err(|e| e.to_string())?;
        let audit = execute(&scratch, Command::new(&opts.auditor).arg(&ir_path))?;
        ensure(audit.code == Some(0), || format!("{name}: no-GC IR auditor refused it: {}", audit.err))?;
        let mut link = Command::new(&opts.clang);
        link.arg("-O1");
        if opts.sanitize { link.args(["-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined"]); }
        link.args(["-x", "ir"]).arg(&ir_path).args(["-x", "c"])
            .args(RUNTIME_FILES.iter().map(|f| runtime.join(f)))
            .args(["-std=c11", "-pthread", "-I"]).arg(root.join("src/main/cpp"))
            .arg("-DORESLANG_SOURCE_ACTOR_TESTING").arg("-o").arg(&binary);
        let linked = execute(&scratch, &mut link)?;
        ensure(linked.code == Some(0), || format!("{name}: link failed: {}", linked.err))?;

        let ran = execute(&scratch, &mut Command::new(&binary))?;
        ensure(ran.code == Some(43), || format!("{name}: exit {:?}, expected 43: {}", ran.code, ran.err))?;
        let routing: Vec<_> = ran.err.lines().filter(|l| l.starts_with("SOURCE_ACTOR_VM_ROUTING_VERIFIED")).collect();
        ensure(routing.len() == 1 && routing[0].contains("domains=4 main=1 cold_carriers=0"),
            || format!("{name}: unexpected routing {routing:?}"))?;
        let receipts: Vec<_> = ran.err.lines().filter(|l| l.starts_with(RECEIPT)).collect();
        ensure(receipts.len() == accepted.len(),
            || format!("{name}: {} receipts for {} actors", receipts.len(), accepted.len()))?;
        for (actor, line) in receipts.iter().enumerate() {
            let values = receipt(line).map_err(|e| format!("{name}: {e}"))?;
            ensure(values[3] == accepted[actor] && values[6] == last_for(name, actor, values[4]),
                || format!("{name}: actor {actor}: {line}"))?;
        }
        inputs.unchanged()?;
        println!("ATTO_NATIVE_ACTOR_GUEST_PASS|case={name}|actors={}|profile={profile}|source_sha256={}|ir_sha256={}|binary_sha256={}|exit=43",
            accepted.len(), sha256(&scratch, &source)?, sha256(&scratch, &ir_path)?, sha256(&scratch, &binary)?);
    }
    println!("ATTO_ACTOR_ISOLATION_MATRIX_PASS|positive=2|negative=2|profile={profile}|compiler_sha256={}|tenant_sandbox=NOT_VERIFIED",
        sha256(&scratch, &compiler)?);
    Ok(())
}

fn main() {
    if let Err(error) = run() {
        eprintln!("ATTO_ACTOR_ISOLATION_FAILED: {error}");
        std::process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const GOOD: &str = "SOURCE_ACTOR_SPAWN_STOP_VERIFIED constructor_on_worker=1 released=1 ready=1 accepted=4 processed=3 abandoned=1 last=22 successful=3 failed=0 failure_code=0";
    const NEW: &str = "  %r = call i32 @ores_actor_i64_heap_scoped_try_new(ptr %h)\n";
    const DROP: &str = "  call void @ores_actor_i64_heap_scoped_drop(ptr %h)\n";

    #[test]
    fn reads_a_receipt() { assert_eq!(receipt(GOOD).unwrap()[6], 22); }

    #[test]
    fn refuses_wrong_receipts() {
        for (from, to) in [("released=1", "released=0"), ("failed=0", "failed=1"), ("abandoned=1", "abandoned=0"),
            ("successful=3", "successful=2"), ("processed=3", "processed=5"), (" last=22", ""),
            ("last=22", "last=22 last=22"), ("last=22", "last=x"), ("last=22", "last=22 other=1"),
            ("constructor_on_worker=1", "constructor_on_worker=0")] {
            assert!(receipt(&GOOD.replacen(from, to, 1)).is_err(), "{from} -> {to}");
        }
    }

    #[test]
    fn keeps_the_two_heaps_apart() {
        assert_eq!((last_for(TWO_HEAPS, 0, 4), last_for(TWO_HEAPS, 1, 4)), (52, 172));
        assert_eq!((last_for(TWO_HEAPS, 1, 0), last_for(MOVE_SEND, 0, 2)), (0, 3));
    }

    #[test]
    fn needs_checked_allocations_and_their_releases() {
        let panic = format!("trap:\n{DROP}  call void @oreslang_source_actor_panic()\n\n");
        let good = format!("entry:\n{NEW}{NEW}\n{panic}next:\n{DROP}{DROP}");
        assert!(owned_heap_ir(&good).is_ok());
        assert!(owned_heap_ir(&good.replacen(NEW, "", 1)).is_err());
        assert!(owned_heap_ir(&format!("entry:\n{NEW}{NEW}\n{panic}next:\n{DROP}")).is_err());
        assert!(owned_heap_ir(&good.replacen("i32 @ores_actor_i64_heap_scoped_try_new(", "void @ores_actor_i64_heap_scoped_new(", 1)).is_err());
        assert!(owned_heap_ir(&format!("{good}  call void @ores_actor_i64_heap_scoped_new(ptr %h)\n")).is_err());
    }
}
