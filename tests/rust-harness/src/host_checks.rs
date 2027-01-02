//! Checks of host C and C++ code that no Atto program reaches.
use crate::{require, run, run_guest, stderr, TempDir, SANITIZE};
use std::{
    collections::{BTreeMap, BTreeSet},
    fs,
    io::{self, BufRead, BufReader, Write},
    net::{TcpListener, TcpStream},
    path::Path,
    process::{Command, Stdio},
};

/// Faults put into the coverage census, each of which its test must notice.
const CENSUS_FAULTS: [(&str, &str, &str); 9] = [
    ("stale generation", "c->entries[token-1].generation != generation", "((void)generation, 0)"),
    ("foreign domain", "domain != c->report.domain", "((void)domain, 0)"),
    ("duplicate receipt", "c->entries[token-1].terminal || processed > accepted", "processed > accepted"),
    ("wrapping sum", "b > UINT64_MAX-a ? UINT64_MAX : a+b", "a+b"),
    ("early export", " || c->receipted != c->used", ""),
    ("unfrozen export", " || !c->frozen", ""),
    (
        "repeat publication",
        "if (c->published) return ORES_COVERAGE_PENDING_V1;",
        "if (0) return ORES_COVERAGE_PENDING_V1;",
    ),
    ("ignored poison", " || c->failed || !c->used", " || !c->used"),
    ("broken conservation", "abandoned != accepted-processed", "0"),
];

/// The census test passes, and aborts for each fault put into the census.
pub fn coverage_census(compiler: &Path, root: &Path) -> Result<(), String> {
    let read = |path: &str| fs::read_to_string(root.join(path)).map_err(|e| format!("{path}: {e}"));
    let header = read("src/main/cpp/oreslang/runtime/NativeCoverageLifecycleV1.h")?;
    let test = read("tests/coverage_lifecycle_v1_test.c")?;
    let temp = TempDir::new("atto-coverage-census-").map_err(|e| e.to_string())?;
    let (source, program) = (temp.path.join("census.c"), temp.path.join("census"));
    fs::write(&source, test).map_err(|e| e.to_string())?;
    for (name, old, new) in [("no fault", "", "")].into_iter().chain(CENSUS_FAULTS) {
        let changed = if old.is_empty() {
            header.clone()
        } else {
            require(header.matches(old).count() == 1, format!("{name}: {old:?} must occur once"))?;
            header.replacen(old, new, 1)
        };
        fs::write(temp.path.join("NativeCoverageLifecycleV1.h"), changed).map_err(|e| e.to_string())?;
        let mut args: Vec<_> = ["-std=c11", "-O0", "-Wall", "-Wextra", "-Werror", "-o"].map(Into::into).to_vec();
        args.extend([program.clone().into_os_string(), source.clone().into_os_string()]);
        let built = run(compiler, &args)?;
        require(built.status.success(), format!("{name}: {}", stderr(&built)))?;
        let ran = run(&program, std::iter::empty::<&str>())?;
        let expected = if old.is_empty() { ran.status.success() } else { aborted(&ran.status) };
        require(expected, format!("{name}: {ran:?}"))?;
    }
    Ok(())
}

fn aborted(status: &std::process::ExitStatus) -> bool {
    use std::os::unix::process::ExitStatusExt;
    const SIGABRT: i32 = 6;
    status.signal() == Some(SIGABRT)
}

fn frame(fields: &[&[u8]]) -> Vec<u8> {
    let mut data = Vec::new();
    for field in fields {
        data.extend(format!("{}:", field.len()).bytes());
        data.extend_from_slice(field);
    }
    data
}

/// Frames for the SQL metadata decoder, and whether each is well formed.
fn sql_frames() -> Vec<(Vec<u8>, bool)> {
    const DOMAIN: &[u8] = b"atto.sql.checked-metadata.v1";
    let mut valid = Vec::new();
    for kind in [&b"INT"[..], b"TEXT", b"BOOL", b"FLOAT"] {
        for nullable in [&b"0"[..], b"1"] {
            let query = "SELECT id FROM a WHERE name='é😀'".as_bytes();
            valid.push(frame(&[DOMAIN, query, b"0", b"1", b"p", kind, nullable, b"1", b"id", kind, nullable]));
        }
    }
    valid.push(frame(&[DOMAIN, b"DELETE FROM a WHERE id = ?", b"1", b"1", b"id", b"INT", b"0", b"0"]));
    valid.push(frame(&[DOMAIN, b"Q", b"0", b"0", b"0"]));
    let mut frames = Vec::new();
    for data in valid {
        frames.extend((0..data.len()).map(|size| (data[..size].to_vec(), false)));
        frames.push(([&data[..], b"!"].concat(), false));
        frames.push((data, true));
    }
    // NUL, and every way for bytes not to be UTF-8.
    for bad in [
        &b"\x00"[..],
        b"\x80",
        b"\xc0\xaf",
        b"\xe0\x80\x80",
        b"\xed\xa0\x80",
        b"\xf4\x90\x80\x80",
        b"\xf5\x80\x80\x80",
        b"\xf0\x9f\x98",
    ] {
        frames.push((frame(&[DOMAIN, &[b"Q", bad].concat(), b"0", b"0", b"0"]), false));
    }
    for fields in [
        &[&b"wrong"[..], b"Q", b"0", b"0", b"0"][..],
        &[DOMAIN, b"", b"0", b"0", b"0"],
        &[DOMAIN, b"Q", b"2", b"0", b"0"],
        &[DOMAIN, b"Q", b"0", b"01", b"0"],
        &[DOMAIN, b"Q", b"0", b"999999", b"0"],
        &[DOMAIN, b"Q", b"0", b"1", b"", b"INT", b"0", b"0"],
        &[DOMAIN, b"Q", b"0", b"1", b"p", b"X", b"0", b"0"],
    ] {
        frames.push((frame(fields), false));
    }
    for data in [&b"01:a"[..], b"999999:x", b"1234567:x", b":", b"-1:x"] {
        frames.push((data.to_vec(), false));
    }
    frames
}

/// Runs the host SQL metadata decoder on well formed and damaged frames.
pub fn sql_metadata(compiler: &Path, root: &Path) -> Result<(), String> {
    let temp = TempDir::new("atto-sql-metadata-").map_err(|e| e.to_string())?;
    let decoder = temp.path.join("decoder");
    let mut args: Vec<_> = ["-std=c++17", "-Wall", "-Wextra", "-Werror", "-o"].map(Into::into).to_vec();
    args.extend([
        decoder.clone().into_os_string(),
        root.join("verification/sql_metadata_decoder.cpp").into_os_string(),
    ]);
    let built = run(compiler, &args)?;
    require(built.status.success(), stderr(&built))?;

    let (mut input, mut expected) = (String::new(), String::new());
    for (data, valid) in sql_frames() {
        let hex: String = data.iter().map(|byte| format!("{byte:02x}")).collect();
        input += &format!("{hex}\n");
        expected += &if valid { format!("ok {hex}\n") } else { "reject\n".to_string() };
    }
    let mut child = Command::new(&decoder)
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .spawn()
        .map_err(|e| e.to_string())?;
    let mut pipe = child.stdin.take().ok_or("the decoder has no stdin")?;
    let writer = std::thread::spawn(move || pipe.write_all(input.as_bytes()));
    let output = child.wait_with_output().map_err(|e| e.to_string())?;
    writer.join().map_err(|_| "writer thread failed")?.map_err(|e| e.to_string())?;
    require(output.status.success(), format!("the decoder failed: {}", output.status))?;
    let actual = crate::stdout(&output);
    for (number, (got, want)) in actual.lines().zip(expected.lines()).enumerate() {
        require(got == want, format!("frame {number}: got {got:?}, expected {want:?}"))?;
    }
    require(actual == expected, "the decoder answered a different number of frames")
}

/// The C interface of the int array region, called from handwritten LLVM IR.
pub fn int_array_abi(clang: &Path, root: &Path) -> Result<(), String> {
    let temp = TempDir::new("atto-int-array-").map_err(|e| e.to_string())?;
    let program = temp.path.join("probe");
    let sources = root.join("src/main/cpp");
    let flags = ["-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-Wno-override-module", "-x", "ir"];
    let linked = Command::new(clang)
        .args(flags)
        .arg(root.join("tests/fixtures/native-int-array-abi.ll"))
        .args(["-x", "c"])
        .arg(sources.join("oreslang/runtime/NativeIntArrayRegion.c"))
        .arg("-I")
        .arg(&sources)
        .arg("-o")
        .arg(&program)
        .output()
        .map_err(|e| format!("{}: {e}", clang.display()))?;
    require(linked.status.success(), format!("clang: {}", stderr(&linked)))?;
    let ran = run(&program, std::iter::empty::<&str>())?;
    require(ran.status.success() && ran.stdout.is_empty() && ran.stderr.is_empty(), format!("probe: {ran:?}"))
}

/// Every C library function the C runtime imports is listed in CLibraryNames.hpp.
pub fn runtime_libc_names(clang: &Path, root: &Path) -> Result<(), String> {
    let sources = root.join("src/main/cpp");
    let header = fs::read_to_string(sources.join("oreslang/backend/CLibraryNames.hpp")).map_err(|e| e.to_string())?;
    let (_, list) = header.split_once("kCLibraryFunctions[] = {").ok_or("CLibraryNames.hpp has no function list")?;
    let listed: BTreeSet<&str> = list.split('"').skip(1).step_by(2).collect();

    let temp = TempDir::new("atto-libc-names-").map_err(|e| e.to_string())?;
    let object = temp.path.join("unit.o");
    let (mut imported, mut defined, mut compiled) = (BTreeMap::new(), BTreeSet::new(), 0);
    for entry in fs::read_dir(sources.join("oreslang/runtime")).map_err(|e| e.to_string())? {
        let unit = entry.map_err(|e| e.to_string())?.path();
        if unit.extension().is_none_or(|kind| kind != "c") {
            continue;
        }
        let built = Command::new(clang)
            .args(["-std=c11", "-I"])
            .arg(&sources)
            .arg("-c")
            .arg(&unit)
            .arg("-o")
            .arg(&object)
            .output()
            .map_err(|e| format!("{}: {e}", clang.display()))?;
        // A source for another platform does not compile here and is not linked here.
        if !built.status.success() {
            continue;
        }
        compiled += 1;
        let symbols = run(Path::new("nm"), [&object])?;
        require(symbols.status.success(), format!("nm: {}", stderr(&symbols)))?;
        for line in String::from_utf8_lossy(&symbols.stdout).lines() {
            let mut words = line.split_whitespace().rev();
            let (Some(name), Some(kind)) = (words.next(), words.next()) else { continue };
            let name = if cfg!(target_os = "macos") { name.strip_prefix('_').unwrap_or(name) } else { name };
            let name = name.split(['$', '@']).next().unwrap_or(name).to_string();
            if kind == "U" {
                imported.entry(name).or_insert_with(|| unit.display().to_string());
            } else {
                defined.insert(name);
            }
        }
    }
    require(compiled >= 30, format!("only {compiled} runtime sources compiled"))?;
    require(imported.contains_key("read"), "the runtime no longer reads through libc; check this test")?;
    imported.retain(|name, _| {
        !defined.contains(name)
            && !listed.contains(name.as_str())
            && !["_", "ores", "atto"].iter().any(|prefix| name.starts_with(prefix))
            && !["stdout", "stderr", "stdin", "environ"].contains(&name.as_str())
    });
    require(imported.is_empty(), format!("add to CLibraryNames.hpp: {imported:?}"))
}

/// Answers requests on one connection, well and badly framed, as the path says.
fn serve(stream: TcpStream) -> io::Result<()> {
    let mut answers = stream.try_clone()?;
    let mut lines = BufReader::new(stream).lines();
    while let Some(request) = lines.next() {
        let request = request?;
        for header in lines.by_ref() {
            if header?.is_empty() {
                break;
            }
        }
        let (answer, close) = match request.split(' ').nth(1) {
            Some("/fixed") => ("Content-Length: 3\r\n\r\nA\0B", false),
            Some("/chunked") => {
                ("Transfer-Encoding: chunked\r\n\r\n2\r\nab\r\n3\r\ncde\r\n0\r\nX-Test: ok\r\n\r\n", false)
            }
            Some("/bad") => ("Content-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n", true),
            Some("/truncated") => ("Content-Length: 5\r\n\r\nab", true),
            Some("/close") => ("Connection: close\r\n\r\nclose", true),
            Some("/huge") => ("Content-Length: 99999999\r\n\r\n", true),
            _ => return Ok(()),
        };
        answers.write_all(format!("HTTP/1.1 200 OK\r\n{answer}").as_bytes())?;
        if close {
            break;
        }
    }
    Ok(())
}

/// Runs the HTTP client test against a server on this machine.
pub fn http_client(test: &Path) -> Result<(), String> {
    let server = TcpListener::bind("127.0.0.1:0").map_err(|e| e.to_string())?;
    let port = server.local_addr().map_err(|e| e.to_string())?.port();
    std::thread::spawn(move || {
        for stream in server.incoming().flatten() {
            std::thread::spawn(move || serve(stream));
        }
    });
    let ran = run(test, [port.to_string()])?;
    require(ran.status.success(), format!("{ran:?}"))
}

/// The IR that `driver` generates for Assert passes the test of the C++ version.
pub fn assert_ir(driver: &Path, clangxx: &Path, root: &Path, optimization: &str, pointers: &str) -> Result<(), String> {
    let temp = TempDir::new("atto-assert-ir-").map_err(|e| e.to_string())?;
    let generated = run(driver, std::iter::empty::<&str>())?;
    require(generated.status.success(), format!("the generator failed: {}", stderr(&generated)))?;
    let ir = crate::stdout(&generated);
    for (function, typed) in [
        ("oreslang_assert_equal_scalar_v0", "%oreslang.assert.scalar.v0*"),
        ("oreslang_assert_trap_bool_v0", "%oreslang.assert.bool_result.v0*"),
    ] {
        let first = match pointers {
            "typed" => typed,
            "opaque" => "ptr ",
            _ => return Err(format!("pointers are typed or opaque, not {pointers:?}")),
        };
        let signature = format!("define void @{function}({first}");
        require(ir.contains(&signature), format!("the IR lacks {signature:?}"))?;
    }
    let (module, program) = (temp.path.join("assert.ll"), temp.path.join("assert"));
    fs::write(&module, ir).map_err(|e| e.to_string())?;
    let linked = Command::new(clangxx)
        .args(["-std=c++17", &format!("-O{optimization}")])
        .args(SANITIZE)
        .arg("-I")
        .arg(root.join("src/main/cpp"))
        .args(["-x", "ir"])
        .arg(module)
        .args(["-x", "c++"])
        .arg(root.join("tests/native_assert_scalar_ir_runtime_test.cpp"))
        .arg("-o")
        .arg(&program)
        .output()
        .map_err(|e| format!("{}: {e}", clangxx.display()))?;
    require(linked.status.success(), format!("clang: {}", stderr(&linked)))?;
    let ran = run_guest(&program)?;
    require(ran.status.success(), format!("{ran:?}"))
}
