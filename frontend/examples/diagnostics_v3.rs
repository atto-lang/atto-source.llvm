//! cargo run --example diagnostics_v3 -- [--isolated-core] UNIT SHA < source.atto
//! The caller declares the compiler revision. No guest artifact is written.
use atto_compiler::diag::DiagnosticDetail;
use atto_compiler::{compile_with_warnings, COMPILER_VERSION, SOURCE_CAP};
use std::{fmt::Write, io::Read, process::ExitCode};
#[path = "../../src/sha256.rs"]
mod sha256;
pub fn json_string(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 || c == '\u{7f}' || c == '\u{2028}' || c == '\u{2029}' => {
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn run() -> Option<ExitCode> {
    let args: Vec<_> = std::env::args().skip(1).collect();
    let (isolated, unit, git) = match args.as_slice() {
        [unit, git] => (false, unit, git),
        [flag, unit, git] if flag == "--isolated-core" => (true, unit, git),
        _ => return None,
    };
    if unit.len() > 512
        || unit.contains([':', '\\'])
        || unit.chars().any(char::is_control)
        || unit.split('/').any(|p| matches!(p, "" | "." | ".."))
        || !matches!(git.len(), 40 | 64)
        || git.bytes().all(|b| b == b'0')
        || !git
            .bytes()
            .all(|b| b.is_ascii_digit() || (b'a'..=b'f').contains(&b))
    {
        return None;
    }
    let mut source = String::new();
    std::io::stdin()
        .take(SOURCE_CAP as u64 + 1)
        .read_to_string(&mut source)
        .ok()?;
    if source.len() > SOURCE_CAP || source.starts_with('\u{feff}') || source.contains('\0') {
        return None;
    }
    let mut items = Vec::new();
    let result = compile_with_warnings(&source, isolated, |warnings| {
        items.extend(
            warnings
                .iter()
                .take(129usize.saturating_sub(items.len()))
                .cloned(),
        );
    });
    let warnings = items.len();
    let accepted = result.is_ok();
    if let Err(error) = result {
        items.push(error)
    }
    if items.len() > 128 {
        return None;
    }
    let mut entries = Vec::new();
    for (i, d) in items.into_iter().enumerate() {
        let (code, severity) = if i < warnings {
            if d.code != "redundant_mut" {
                return None;
            }
            ("W_REDUNDANT_VAL_MUT", "warning")
        } else {
            if !d.code.starts_with("E_")
                || d.code.len() > 128
                || d.code.split('_').any(|part| {
                    part.is_empty()
                        || !part
                            .bytes()
                            .all(|b| b.is_ascii_uppercase() || b.is_ascii_digit())
                })
            {
                return None;
            }
            (d.code, "error")
        };
        if d.message.len() > 8192 {
            return None;
        }
        let (line, col) = (d.pos.line, d.pos.col);
        let valid = line > 0
            && col > 0
            && source.split('\n').nth(line as usize - 1).is_some_and(|s| {
                col as usize <= s.strip_suffix('\r').unwrap_or(s).chars().count() + 1
                    && (i >= warnings || s.chars().skip(col as usize - 1).take(3).eq("mut".chars()))
            });
        let (pos, precision) = if valid {
            (
                format!(r#"{{"line":{line},"col":{col}}}"#),
                "compiler_reported_start",
            )
        } else {
            ("null".into(), "unknown")
        };
        let valid_type = |s: &str| {
            !s.trim().is_empty() && s.len() <= 512 && !s.chars().any(char::is_control)
        };
        let (expected, actual, rule) = match (code, d.detail.as_deref()) {
            ("E_TYPE", Some(DiagnosticDetail::TypeMismatch { expected, actual }))
                if valid_type(expected) && valid_type(actual) && expected != actual =>
            {
                (json_string(expected), json_string(actual), "null")
            }
            ("E_MOVED", Some(DiagnosticDetail::MovedValueAccess)) => (
                "null".into(),
                "null".into(),
                r#""strict_ownership""#,
            ),
            _ => ("null".into(), "null".into(), "null"),
        };
        entries.push(format!(r#"{{"code":"{code}","severity":"{severity}","message":{},"position":{pos},"precision":"{precision}","expected":{expected},"actual":{actual},"rule":{rule},"fixes":[]}}"#,json_string(&d.message)));
    }
    let target = if isolated {
        "wasm32-isolated"
    } else {
        "wasm32-browser"
    };
    let outcome = if accepted { "accepted" } else { "rejected" };
    println!(
        r#"{{"schema":"atto-compiler-diagnostics-v3","unit":{},"source_sha256":"{}","compiler":"atto-source.llvm","compiler_version":"{COMPILER_VERSION}","compiler_git_sha":"{git}","backend":"llvm","target":"{target}","outcome":"{outcome}","diagnostics":[{}],"profile_compliance":"NOT_VERIFIED"}}"#,
        json_string(unit),
        sha256::hex_digest(source.as_bytes()),
        entries.join(",")
    );
    Some(ExitCode::from(u8::from(!accepted)))
}

fn main() -> ExitCode {
    run().unwrap_or(ExitCode::from(2))
}
