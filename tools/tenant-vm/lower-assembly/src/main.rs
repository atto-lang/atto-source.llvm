//! EXPERIMENTAL. Compiles AttoAssembly programs to one guest library for an in-process tenant VM.
//!
//! `ATAB programs -> VALIDATE -> Cranelift or clang -> guest library + manifest`
//!
//! The validator and the compiler are the security boundary here, as `atto-lower-guest` is for Wasm. AttoAssembly is not an
//! approved format for untrusted code yet, so hosts must treat what this writes as reviewed code only.
use atto_lower_guest::library::{library_name, link, quoted, replace, Rules, Work};
use atto_lower_guest::tools::{limit_this_process, Limits};
use atto_lower_guest::{refuse, sha256, Refused};
use std::collections::HashSet;
use std::fs;
use std::path::{Path, PathBuf};

const MAX_PROGRAM_BYTES: usize = 65_536;
const MAX_PROGRAMS: usize = 64;
/// Comments and spaces take room too.
const MAX_INPUT_BYTES: u64 = 1 << 20;

const USAGE: &str = "usage: atto-lower-assembly PROGRAM... --out FOLDER [options]

EXPERIMENTAL: only for code that somebody reviewed.
Each PROGRAM is an AttoAssembly module, version 3 to 9, and becomes one actor kind, in this order.
It is binary, or hexadecimal digits with spaces and # comments.
  --backend cranelift|llvm  (cranelift)
  --clang FILE              links, and compiles for the llvm backend
  --nm, --objdump FILE
  --tool-seconds N          CPU time for this tool and for each tool it runs (120)
  --tool-memory-bytes N     address space for each, on Linux (4 GiB)";

struct Options {
    programs: Vec<PathBuf>,
    out: PathBuf,
    llvm: bool,
    clang: String,
    nm: String,
    objdump: String,
    limits: Limits,
}

impl Options {
    fn read(mut arguments: impl Iterator<Item = String>) -> Result<Self, String> {
        let mut options = Self {
            programs: Vec::new(),
            out: PathBuf::new(),
            llvm: false,
            clang: "clang".into(),
            nm: "nm".into(),
            objdump: "objdump".into(),
            limits: Limits { seconds: 120, memory_bytes: 4 << 30 },
        };
        while let Some(argument) = arguments.next() {
            if !argument.starts_with("--") {
                options.programs.push(argument.into());
                continue;
            }
            let value = arguments.next().ok_or(format!("{argument} needs a value"))?;
            let number = || value.parse().ok().filter(|n| *n > 0).ok_or(format!("bad number for {argument}: {value}"));
            match argument.as_str() {
                "--out" => options.out = value.into(),
                "--backend" => {
                    options.llvm = match value.as_str() {
                        "cranelift" => false,
                        "llvm" => true,
                        _ => return Err(format!("no backend {value}")),
                    }
                }
                "--clang" => options.clang = value,
                "--nm" => options.nm = value,
                "--objdump" => options.objdump = value,
                "--tool-seconds" => options.limits.seconds = number()?,
                "--tool-memory-bytes" => options.limits.memory_bytes = number()?,
                _ => return Err(format!("no option {argument}")),
            }
        }
        if options.out.as_os_str().is_empty() || options.programs.is_empty() {
            return Err("needs a program and --out".into());
        }
        Ok(options)
    }
}

/// The bytes of a program, from either form.
fn decode(source: &[u8]) -> Result<Vec<u8>, Refused> {
    let program = if source.starts_with(b"ATAB") {
        source.to_vec()
    } else {
        let Ok(text) = std::str::from_utf8(source) else { return refuse("neither AttoAssembly nor hexadecimal") };
        let mut program = Vec::new();
        for word in text.lines().flat_map(|line| line.split('#').next().unwrap_or("").split_whitespace()) {
            if word.len() % 2 != 0 || !word.bytes().all(|digit| digit.is_ascii_hexdigit()) {
                return refuse(format!("not whole bytes in hexadecimal: {word}"));
            }
            for at in (0..word.len()).step_by(2) {
                program.push(u8::from_str_radix(&word[at..at + 2], 16).map_err(|error| Refused(error.to_string()))?);
            }
        }
        program
    };
    if program.len() > MAX_PROGRAM_BYTES {
        return refuse(format!("a program of {} bytes is too large", program.len()));
    }
    // A later version stays out until the tests of the tenant VM cover it, even if the compilers know it.
    if program.starts_with(b"ATAB") && !matches!(program.get(4), Some(3..=9)) {
        return refuse("only versions 3 to 9 run in a tenant VM");
    }
    Ok(program)
}

fn read(path: &Path) -> Result<Vec<u8>, Refused> {
    let about = |why: String| Refused(format!("{}: {why}", path.display()));
    let size = fs::metadata(path).map_err(|error| about(error.to_string()))?.len();
    if size > MAX_INPUT_BYTES {
        return Err(about(format!("{size} bytes is too large")));
    }
    decode(&fs::read(path)?).map_err(|Refused(why)| about(why))
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|byte| format!("{byte:02x}")).collect()
}

fn lower(options: &Options) -> Result<String, Refused> {
    if options.programs.len() > MAX_PROGRAMS {
        return refuse(format!("more than {MAX_PROGRAMS} programs"));
    }
    // The validator and Cranelift run in this process, on input that a tenant chose.
    limit_this_process(&options.limits)?;
    let programs = options.programs.iter().map(|path| read(path)).collect::<Result<Vec<_>, _>>()?;
    let bytes: Vec<&[u8]> = programs.iter().map(Vec::as_slice).collect();
    let clang_version = options.limits.text("clang", &options.clang, &["--version"])?;
    let clang_version = clang_version.lines().next().unwrap_or("");
    let (object, key) = if options.llvm {
        let clang = atto_assembly_llvm::Clang::new(&options.clang).map_err(Refused)?;
        (clang.compile_tenant_module(&bytes).map_err(Refused)?, clang.tenant_artifact_key(&bytes))
    } else {
        let key = atto_assembly_cranelift::tenant_artifact_key(&bytes).map_err(Refused)?;
        (atto_assembly_cranelift::compile_tenant_module(&bytes).map_err(Refused)?, key)
    };

    let work = Work::new()?;
    let (objects, library) = ([work.file("guest.o")], work.file(library_name()));
    fs::write(&objects[0], object)?;
    link(&options.limits, &options.clang, &objects, &library)?;
    Rules {
        limits: &options.limits,
        nm: &options.nm,
        objdump: &options.objdump,
        writable: None,
        trusted: HashSet::new(),
        // The format has no indirect call. Those in the library go through the host's table, which no tenant can write.
        clamped: false,
    }
    .check(&objects, &library)?;
    let library = fs::read(library)?;
    let digest = sha256::hex(&library);

    let name = library_name();
    let backend = if options.llvm { "llvm" } else { "cranelift" };
    let sources: Vec<String> = options
        .programs
        .iter()
        .zip(&programs)
        .map(|(path, program)| {
            let input = path.file_name().map(|name| name.to_string_lossy().into_owned()).unwrap_or_default();
            format!(r#"{{"input": {}, "sha256": "{}"}}"#, quoted(&input), sha256::hex(program))
        })
        .collect();
    // contracts/tenant-vm-assembly-guest-v1 defines the manifest, and a new field needs a new version of it.
    let manifest = format!(
        r#"{{
  "schema": "atto-tenant-vm-assembly-guest-v1",
  "experimental": true,
  "library": "{name}",
  "sha256": "{digest}",
  "backend": "{backend}",
  "artifact_key": "{}",
  "programs": [{}],
  "clang": {}
}}
"#,
        hex(&key),
        sources.join(", "),
        quoted(clang_version),
    );
    // Only what passed every check gets here. A reader between the two sees a digest that does not match, and refuses.
    fs::create_dir_all(&options.out)?;
    replace(&options.out.join(name), &library)?;
    let about = options.out.join("actors.json"); // from atto-lower-guest, and about another library
    if about.exists() {
        fs::remove_file(&about)?;
    }
    replace(&options.out.join("manifest.json"), manifest.as_bytes())?;
    Ok(format!(r#"{{"sha256": "{digest}", "library": "{name}", "backend": "{backend}", "experimental": true}}"#))
}

fn main() {
    let options = match Options::read(std::env::args().skip(1)) {
        Ok(options) => options,
        Err(why) => {
            eprintln!("{why}\n{USAGE}");
            std::process::exit(64);
        }
    };
    match lower(&options) {
        Ok(summary) => println!("{summary}"),
        Err(Refused(why)) => {
            eprintln!("REFUSED: {why}");
            std::process::exit(2);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_both_forms() {
        assert_eq!(decode(b"41 54 4142 # ATAB\n\n06 fF# the end").unwrap(), b"ATAB\x06\xff");
        assert_eq!(decode(b"ATAB\x06\xff").unwrap(), b"ATAB\x06\xff");
        assert!(decode(b"ATAB\x03").is_ok() && decode(b"ATAB\x09").is_ok());
        for bad in [&b"ATAB"[..], b"ATAB\x02", b"ATAB\x0a", b"41544142 0a"] {
            assert!(decode(bad).unwrap_err().0.contains("versions 3 to 9"), "{bad:?}");
        }
        for bad in [&b"4"[..], b"4g", b"+1", b"41 5", b"\xff\xfe", "é1".as_bytes()] {
            assert!(decode(bad).is_err(), "{bad:?}");
        }
        assert!(decode(&b"00".repeat(MAX_PROGRAM_BYTES + 1)).is_err());
    }

    #[test]
    fn refuses_what_is_no_guest() {
        let folder = Work::new().unwrap();
        let refusal = |programs: &[&str]| {
            let mut line = vec!["--out".to_string(), folder.file("out")];
            for (i, program) in programs.iter().enumerate() {
                let path = folder.file(&format!("{i}.hex"));
                fs::write(&path, program).unwrap();
                line.push(path);
            }
            let mut said = String::new();
            for backend in ["cranelift", "llvm"] {
                let line = line.iter().cloned().chain(["--backend".into(), backend.into()]);
                match lower(&Options::read(line).unwrap_or_else(|why| panic!("{why}"))) {
                    Ok(out) => panic!("{backend} took {programs:?}: {out}"),
                    Err(Refused(why)) => said = why,
                }
            }
            assert!(!Path::new(&folder.file("out")).exists(), "something was written for {programs:?}");
            said
        };
        let good = "41544142 06 08 01 01 00 00 01 00 43 ff";
        assert!(refusal(&[""]).len() > 1);
        refusal(&["41544142 00 01 2a000000 ff"]); // version 0 is not for tenants
        refusal(&["41544142 06 08 01 01 00 00 01 00 43"]); // no end
        refusal(&["41544142 06 08 01 01 00 00 01 00 43 ff 00"]); // more after the end
        refusal(&["41544142 06 08 01 01 00 00 01 00 ff"]); // no result
        refusal(&["41544142 06 1f 01 01 00 00 01 00 43 ff"]); // too much memory
        refusal(&["41544142 06 08 01 01 00 00 01 00 0100000000 40 00 ff"]); // starts an actor without saying so
        let unknown = refusal(&[good, "41544142 06 08 01 01 00 00 01 01 0100000000 40 02 ff"]);
        assert!(unknown.contains("kind"), "{unknown}");
        refusal(&[good, "41544142"]); // the second of two
        refusal(&[good; MAX_PROGRAMS + 1]);
    }

    #[test]
    fn options_are_exact() {
        let read = |line: &str| Options::read(line.split(' ').map(String::from));
        let options = read("a.hex b.hex --out x --backend llvm --tool-seconds 5").unwrap_or_else(|why| panic!("{why}"));
        assert!(options.llvm && options.programs.len() == 2 && options.limits.seconds == 5);
        for bad in [
            "a.hex",
            "--out x",
            "a --out",
            "a --out x --backend other",
            "a --out x --tool-seconds 0",
            "a --out x --mode guard",
        ] {
            assert!(read(bad).is_err(), "{bad}");
        }
    }
}
