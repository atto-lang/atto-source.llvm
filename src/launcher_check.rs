//! In-memory check-only adapter. No clang, guest execution or artifact publication.
//! Unsupported native capabilities and invocation errors are not source rejection.
use std::io::Read;
use std::path::Path;

fn source_rejection(message: &str) -> bool {
    // compile_ir currently returns text. Admit only the already observed
    // positioned semantic codes; unrecognized diagnostics remain no-verdict.
    let mut parts = message.splitn(4, ':');
    let position = |s: Option<&str>| s.and_then(|v| v.parse::<u32>().ok()).is_some_and(|v| v > 0);
    position(parts.next())
        && position(parts.next())
        && matches!(parts.next().map(str::trim), Some("E_TYPE" | "E_UNBOUND"))
        && parts.next().is_some_and(|s| !s.trim().is_empty())
}

pub fn run(args: &[String]) -> i32 {
    let path = match args {
        [check, path] if check == "--check" => path,
        [policy, check, path] if policy == "--permission-check=runtime" && check == "--check" => path,
        _ => {
            eprintln!("E_ARGS: check requires exactly one source and no additional mode or output");
            return 2;
        }
    };
    if path.starts_with('-') || !path.ends_with(".atto") {
        eprintln!("E_INPUT: expected one .atto source");
        return 2;
    }
    let path = Path::new(path);
    let mut source = String::new();
    if !std::fs::symlink_metadata(path).is_ok_and(|m| m.is_file())
        || std::fs::File::open(path)
            .and_then(|file| file.take((atto_compiler::SOURCE_CAP + 1) as u64).read_to_string(&mut source))
            .is_err()
        || source.len() > atto_compiler::SOURCE_CAP
    {
        eprintln!("E_INPUT: source unavailable or outside check profile");
        return 2;
    }
    match super::compile_ir(&source) {
        Ok(_) => 0,
        Err(message) => {
            eprintln!("{message}");
            if source_rejection(&message) { 1 } else { 2 }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::source_rejection;
    #[test]
    fn only_positioned_known_semantic_errors_are_rejections() {
        for message in ["1:30: E_TYPE: return type", "1:1: E_UNBOUND: name"] {
            assert!(source_rejection(message));
        }
        for message in ["E_TYPE: generic", "0:1: E_TYPE: bad", "1:1: E_UNSUPPORTED: type",
                        "1:1: E_TYPE:", "E_INPUT: cannot read", "E_CLANG: failed"] {
            assert!(!source_rejection(message));
        }
    }
}
