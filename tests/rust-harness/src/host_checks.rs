//! Checks of host C and C++ code that no Atto program reaches.
use crate::{require, run, stderr, TempDir};
use std::{
    fs,
    io::Write,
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
