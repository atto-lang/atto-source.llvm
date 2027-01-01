//! Modules the lowering pipeline must refuse, and mutations of some it accepts. Nothing here may crash the tool, and
//! whatever is refused must leave no library behind. What is accepted after a mutation is run, with hostile inputs.
//!
//! usage: LOWER RUNNER HOSTILE_WAT LOWERED_FOLDER [options of LOWER]
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

const MUTATIONS: u32 = 300;
const SURVIVORS: u32 = 25;
const TURN: &str = r#"(func (export "turn") (param i64 i32 i32 i32 i32 i32) (result i64)"#;
const MEMORY: &str = r#"(import "env" "memory" (memory 2 2))"#;

/// Each is valid Wasm that some engine would run, and that this path must not. Before the turn function.
const REFUSE: [(&str, &str); 12] = [
    ("defines its own memory", "(memory 1)"),
    ("no memory at all", ""),
    ("memory larger than an actor", r#"(import "env" "memory" (memory 3))"#),
    ("memory maximum larger than an actor", r#"(import "env" "memory" (memory 2 65536))"#),
    ("function import", r#"MEMORY (import "env" "system" (func (param i32)))"#),
    ("host import with the wrong signature", r#"MEMORY (import "env" "oreslang_vm_send" (func (param i32)))"#),
    ("host import from another module", r#"MEMORY (import "wasi" "oreslang_vm_send" (func (param i64 i64)))"#),
    ("global import", r#"MEMORY (import "env" "secret" (global i64))"#),
    ("table import", r#"MEMORY (import "env" "t" (table 1 funcref))"#),
    ("growable table", "MEMORY (table 1 funcref)"),
    ("enormous table", "MEMORY (table 100000 100000 funcref)"),
    ("start function", "MEMORY (func $s) (start $s)"),
];

/// The same numbers in every run, so that a failure can be repeated.
struct Random(u64);
impl Random {
    fn below(&mut self, limit: usize) -> usize {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0.wrapping_mul(0x2545_F491_4F6C_DD1D) >> 33) as usize % limit
    }
    fn byte(&mut self) -> u8 {
        self.below(256) as u8
    }
}

struct Test {
    lower: String,
    options: Vec<String>,
    folder: PathBuf,
    failures: u32,
}

impl Test {
    fn fail(&mut self, message: String) {
        println!("  FAIL {message}");
        self.failures += 1;
    }

    /// Whether the tool accepted it, and what it said.
    fn lower(&mut self, name: &str, input: &Path, out: &Path, more: &[&str]) -> bool {
        let mut command = Command::new(&self.lower);
        command.arg(input).arg("--out").arg(out).args(&self.options).args(more);
        let result = command.output().expect("run the tool");
        let said = String::from_utf8_lossy(&result.stderr).into_owned();
        if !result.status.success() && !(result.status.code() == Some(2) && said.starts_with("REFUSED: ")) {
            self.fail(format!("{name} crashed the tool: {}: {said}", result.status));
        }
        result.status.success()
    }

    fn refused(&mut self, name: &str, input: &Path) {
        let out = self.folder.join("refused");
        if self.lower(name, input, &out, &[]) {
            self.fail(format!("accepted: {name}"));
        }
        if fs::read_dir(&out).is_ok_and(|mut files| files.next().is_some()) {
            self.fail(format!("left something behind: {name}"));
        }
        let _ = fs::remove_dir_all(&out);
    }

    fn file(&self, name: &str, contents: impl AsRef<[u8]>) -> PathBuf {
        let path = self.folder.join(name);
        fs::write(&path, contents).expect("write");
        path
    }

    fn assemble(&self, wat: &Path) -> Vec<u8> {
        let at = self.options.iter().position(|option| option == "--wat2wasm").expect("--wat2wasm");
        let wasm = self.folder.join("assembled.wasm");
        let status = Command::new(&self.options[at + 1]).arg(wat).arg("-o").arg(&wasm).status().expect("wat2wasm");
        assert!(status.success(), "wat2wasm");
        fs::read(wasm).expect("read")
    }

    fn hostile_modules(&mut self) {
        let mut cases: Vec<(String, String)> = REFUSE
            .iter()
            .map(|(name, parts)| {
                let parts = parts.replace("MEMORY", MEMORY);
                (name.to_string(), format!("(module {parts} {TURN} (i64.const 0)))"))
            })
            .collect();
        cases.extend([
            ("exports memory".into(), format!(r#"(module {MEMORY} (export "m" (memory 0)) {TURN} (i64.const 0)))"#)),
            ("missing turn".into(), format!(r#"(module {MEMORY} (func (export "other")))"#)),
            (
                "too many locals".into(),
                format!("(module {MEMORY} {TURN} (local {}) (i64.const 0)))", "i64 ".repeat(5000)),
            ),
        ]);
        for (name, wat) in &cases {
            let path = self.file("case.wat", wat);
            self.refused(name, &path);
        }
        // Binary only, so that no text assembler decides whether the attack gets as far as the tool. The unit tests of
        // `admit` have the rest.
        let memory = |flags: u8| [b"\0asm\x01\0\0\0\x02\x10\x01\x03env\x06memory\x02", &[flags, 2, 2][..]].concat();
        let binary = [
            ("shared memory", memory(3)),
            ("64-bit memory", memory(5)),
            ("not wasm", b"\x7fELF\x02\x01\x01\0".to_vec()),
            ("empty", Vec::new()),
        ];
        for (name, data) in &binary {
            let path = self.file("case.wasm", data);
            self.refused(name, &path);
        }
        let path = self.file("case.txt", "");
        self.refused("unknown input type", &path);
        println!("  {} hostile modules refused", cases.len() + binary.len() + 1);
    }

    /// Mutations of a valid module. The tool may accept or refuse them, but never crash or hang.
    fn mutations(&mut self, random: &mut Random) {
        let good = self.file("good.wat", format!("(module {MEMORY} {TURN} (i64.const 0)))"));
        let good = self.assemble(&good);
        let path = self.file("good.wasm", &good);
        let out = self.folder.join("mutant");
        if !self.lower("a valid module", &path, &out, &[]) {
            self.fail("a valid module was refused".into());
        }
        let mut accepted = 0;
        for i in 0..MUTATIONS {
            let mut mutant = good.clone();
            for _ in 0..=random.below(4) {
                let at = 8 + random.below(mutant.len() - 8);
                match random.below(10) {
                    0..6 => mutant[at] = random.byte(),
                    6..8 => drop(mutant.remove(at)),
                    _ => mutant.insert(at, random.byte()),
                }
            }
            let path = self.file("mutant.wasm", &mutant);
            accepted += u32::from(self.lower(&format!("mutation {i}"), &path, &out, &[]));
        }
        println!("  {MUTATIONS} mutations: {accepted} accepted, the others refused");
    }

    /// What matters most: mutate the code of a hostile module, and run what gets through. Whatever the pipeline accepts
    /// must stay in its cage, or end only its own VM. Validation refuses most mutants, so this draws until it has enough.
    fn run_mutants(&mut self, random: &mut Random, runner: &str, hostile: &Path, lowered: &Path) {
        // Memory accesses and their immediates, where an escape would be, and small values, which turn calls into calls
        // of the host's functions.
        const LIKELY: [u8; 15] = [0x28, 0x29, 0x36, 0x37, 0x2D, 0x3A, 0x10, 0x11, 0x40, 0x3F, 0x24, 0x23, 0, 1, 2];
        let original = self.assemble(hostile);
        let code = code_section(&original);
        let name = "fuzz_mutant";
        let (mut draws, mut survivors) = (0, 0);
        while survivors < SURVIVORS && draws < SURVIVORS * 200 {
            draws += 1;
            let mut mutant = original.clone();
            for _ in 0..=random.below(3) {
                let at = code.start + random.below(code.len());
                let likely = random.below(LIKELY.len() + 2);
                mutant[at] = LIKELY.get(likely).copied().unwrap_or_else(|| random.byte());
            }
            let path = self.file("survivor.wasm", &mutant);
            let mode = if survivors % 2 == 1 { "guard" } else { "bounds" };
            if !self.lower("a mutant", &path, &lowered.join(name), &["--mode", mode]) {
                continue;
            }
            survivors += 1;
            let run = Command::new(runner).arg(lowered).args(["--run-accepted", name]).output().expect("run");
            if !run.status.success() {
                let keep = std::env::temp_dir().join(format!("tenant-vm-escape-{survivors}.wasm"));
                fs::write(&keep, &mutant).expect("keep the mutant");
                let said = String::from_utf8_lossy(&run.stderr).into_owned();
                self.fail(format!("mutant {survivors} ({mode}): {}, kept at {}\n{said}", run.status, keep.display()));
            }
        }
        println!("  {draws} code mutations, {survivors} accepted by the pipeline and run with hostile inputs");
        if survivors < SURVIVORS {
            self.fail("too few mutants survived to test much".into());
        }
    }
}

fn code_section(module: &[u8]) -> std::ops::Range<usize> {
    let mut at = 8;
    while at < module.len() {
        let id = module[at];
        let (mut size, mut shift) = (0, 0);
        loop {
            at += 1;
            size |= usize::from(module[at] & 0x7F) << shift;
            shift += 7;
            if module[at] & 0x80 == 0 {
                break;
            }
        }
        at += 1;
        if id == 10 {
            return at..at + size;
        }
        at += size;
    }
    panic!("the hostile module has no code section");
}

fn main() {
    let arguments: Vec<String> = std::env::args().skip(1).collect();
    let [lower, runner, hostile, lowered, options @ ..] = &arguments[..] else {
        panic!("usage: LOWER RUNNER HOSTILE_WAT LOWERED_FOLDER [options of LOWER]");
    };
    let folder = std::env::temp_dir().join(format!("tenant-vm-admission-{}", std::process::id()));
    fs::create_dir(&folder).expect("make a work folder");
    let mut test = Test { lower: lower.clone(), options: options.to_vec(), folder, failures: 0 };
    let mut random = Random(0xA110);
    test.hostile_modules();
    test.mutations(&mut random);
    test.run_mutants(&mut random, runner, Path::new(hostile), Path::new(lowered));
    let _ = fs::remove_dir_all(&test.folder);
    println!("{}", if test.failures == 0 { "ADMISSION_PASS" } else { "ADMISSION_FAIL" });
    std::process::exit(i32::from(test.failures != 0));
}
