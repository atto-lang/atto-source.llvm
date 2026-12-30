//! Checked scalar machine input for native compiler hosts.
//! Only the explicit build tool receives source. Guest text never supplies
//! executable names, paths, flags, identifiers, or raw instructions.
use std::io::Write;
use std::process::{Command, Stdio};

#[derive(Clone, Copy)]
enum Op {
    Param(u8),
    Zero(u8),
}
struct Program {
    arity: u8,
    ops: Vec<Op>,
}

fn parse(line: &[u8]) -> Option<Program> {
    let mut words = line.strip_suffix(b"\n")?.split(|b| *b == b' ');
    if words.next()? != b"atto.scalar.projection.v1" {
        return None;
    }
    let &[n @ b'1'..=b'4'] = words.next()? else {
        return None;
    };
    let arity = n - b'0';
    let mut ops = Vec::new();
    let mut depth = 0;
    for word in words {
        let &[kind, digit @ b'0'..=b'3'] = word else {
            return None;
        };
        let slot = digit - b'0';
        if slot >= arity || ops.len() >= 127 {
            return None;
        }
        ops.push(match kind {
            b'p' => {
                depth += 1;
                Op::Param(slot)
            }
            b'z' if depth >= 2 => {
                depth -= 1;
                Op::Zero(slot)
            }
            _ => return None,
        });
    }
    (depth == 1).then_some(Program { arity, ops })
}

pub enum Target {
    Llvm,
    Wasm,
}

/// Explicit compiler mode. The absolute checker path is trusted build configuration.
pub fn compile(args: &[String], target: Target) -> Result<(), String> {
    let [_, checker] = args else {
        return Err("expected --machine-v1 /absolute/path/to/checker".into());
    };
    if !std::path::Path::new(checker).is_absolute() {
        return Err("absolute checker path required".into());
    }
    let output = Command::new(checker)
        .arg("projection")
        .stdin(Stdio::inherit())
        .output()
        .map_err(|e| format!("machine checker: {e}"))?;
    if !output.status.success() || !output.stderr.is_empty() {
        if output.status.code() == Some(1)
            && output.stdout.is_empty()
            && output.stderr.starts_with(b"E_SM_")
        {
            return Err(String::from_utf8_lossy(&output.stderr).trim_end().into());
        }
        return Err("machine checker failed".into());
    }
    let bytes = match target {
        Target::Llvm => llvm(&output.stdout),
        Target::Wasm => wasm(&output.stdout),
    }
    .ok_or("invalid machine projection")?;
    std::io::stdout()
        .lock()
        .write_all(&bytes)
        .map_err(|e| e.to_string())
}

fn llvm(bytes: &[u8]) -> Option<Vec<u8>> {
    use std::fmt::Write;
    let p = parse(bytes)?;
    let params = (0..p.arity)
        .map(|i| format!("i64 %p{i}"))
        .collect::<Vec<_>>()
        .join(", ");
    let mut out = format!("define i64 @entry({params}) {{\n");
    let mut stack = Vec::new();
    for (id, op) in p.ops.iter().enumerate() {
        match op {
            Op::Param(i) => stack.push(format!("%p{i}")),
            Op::Zero(i) => {
                let other = stack.pop()?;
                let zero = stack.pop()?;
                writeln!(out, "  %test{id} = icmp eq i64 %p{i}, 0").ok()?;
                writeln!(
                    out,
                    "  %v{id} = select i1 %test{id}, i64 {zero}, i64 {other}"
                )
                .ok()?;
                stack.push(format!("%v{id}"));
            }
        }
    }
    writeln!(out, "  ret i64 {}\n}}", stack.pop()?).ok()?;
    Some(out.into_bytes())
}

fn sized(out: &mut Vec<u8>, data: &[u8]) {
    let mut n = data.len();
    while n >= 128 {
        out.push((n as u8) | 128);
        n >>= 7;
    }
    out.push(n as u8);
    out.extend_from_slice(data);
}

fn wasm(bytes: &[u8]) -> Option<Vec<u8>> {
    let p = parse(bytes)?;
    let mut out = b"\0asm\x01\0\0\0".to_vec();
    let mut sig = vec![1, 0x60, p.arity];
    sig.extend(vec![0x7e; p.arity as usize]);
    sig.extend([1, 0x7e]);
    out.push(1);
    sized(&mut out, &sig);
    out.extend([3, 2, 1, 0]);
    out.extend(b"\x07\x09\x01\x05entry\0\0");
    let mut body = vec![0]; // no locals
    for op in p.ops {
        match op {
            Op::Param(i) => body.extend([0x20, i]),
            Op::Zero(i) => body.extend([0x20, i, 0x50, 0x1b]), // local.get, i64.eqz, select
        }
    }
    body.push(0x0b);
    let mut code = vec![1];
    sized(&mut code, &body);
    out.push(10);
    sized(&mut out, &code);
    Some(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn rejects_invalid_projections() {
        for s in [
            "0 p0",
            "5 p0",
            "1 p1",
            "1 z0",
            "2 p0 z1",
            "1 p0 p0",
            "1 p0\np0",
            "2 p0 z0 p1",
            "1 p0;",
            "1 p0 ",
        ] {
            let line = format!("atto.scalar.projection.v1 {s}\n");
            assert!(llvm(line.as_bytes()).is_none() && wasm(line.as_bytes()).is_none());
        }
        let huge = format!("atto.scalar.projection.v1 1 p0{}\n", " p0 z0".repeat(64));
        assert!(parse(huge.as_bytes()).is_none());
    }
    #[test]
    fn all_arities() {
        for n in 1..=4 {
            let input = format!("atto.scalar.projection.v1 {n} p{}\n", n - 1);
            assert!(wasm(input.as_bytes()).is_some() && llvm(input.as_bytes()).is_some());
        }
    }
}
