// JVM differential test emitter for the bounded signal plan.
// This is independent of the production Java frontend and GraalVM runtime.
use atto_compiler::reactive_plan::{parse, Op};
use std::io::Read;
fn emit(source: &str) -> Result<String, &'static str> {
    let mut out = String::from("public final class ReactiveGuest { public static long run() {\n");
    for op in parse(source)? {
        match op {
            Op::Cell(d, v) => out += &format!("long v{d} = {v}L;\n"),
            Op::Equal(d, s, k) => out += &format!("v{d} = v{s} == {k}L ? 1 : 0;\n"),
            Op::If(s, v) => out += &format!("if (v{s} == {}) {{\n", i32::from(v)),
            Op::EndIf => out += "}\n",
            Op::Offset(d, s, k) => out += &format!("v{d} = Math.addExact(v{s}, {k}L);\n"),
            Op::Product(d, s, k) => out += &format!("v{d} = Math.multiplyExact(v{s}, {k}L);\n"),
            Op::Sum(d, a, b) => out += &format!("v{d} = Math.addExact(v{a}, v{b});\n"),
            Op::Choose(d, f, a, b) => out += &format!("v{d} = v{f} != 0 ? v{a} : v{b};\n"),
            Op::Observe(s, d) => out += &format!("long previous{d} = v{s}; v{d} = v{s};\n"),
            Op::Notify(s, d) => {
                out += &format!("if (previous{d} != v{s}) {{ previous{d} = v{s}; v{d} = v{s}; }}\n")
            }
            Op::Assign(d, v) | Op::Increase(d, v) => {
                if matches!(op, Op::Increase(..)) {
                    out += &format!("v{d} = Math.addExact(v{d}, {v}L);\n");
                } else {
                    out += &format!("v{d} = {v}L;\n");
                }
            }
            Op::Return(d) => out += &format!("return v{d};\n"),
        }
        if out.len() > 65536 {
            return Err("reactive expansion limit");
        }
    }
    out += "} public static void main(String[] args) { System.out.println(run()); } }";
    Ok(out)
}
fn main() {
    let mut src = String::new();
    if std::io::stdin()
        .take(65537)
        .read_to_string(&mut src)
        .is_err()
        || src.len() > 65536
    {
        std::process::exit(2)
    }
    match emit(&src) {
        Ok(out) => println!("{out}"),
        Err(e) => {
            eprintln!("E_REACTIVE_INT: {e}");
            std::process::exit(2)
        }
    }
}
