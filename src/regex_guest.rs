//! Lower a validated closed match to native LLVM. No regex source, pattern
//! names, runtime allocation, guest memory, or host regex calls in the IR.
use atto_compiler::regex_pattern_v1::Plan;
use std::fmt::Write;

fn table<T: std::fmt::Display>(out: &mut String, name: &str, ty: &str, data: &[T]) {
    write!(out, "@{name} = private constant [{} x {ty}] [", data.len()).unwrap();
    for (i, value) in data.iter().enumerate() {
        if i != 0 { out.push_str(", "); }
        write!(out, "{ty} {value}").unwrap();
    }
    out.push_str("]\n");
}

pub fn emit(plan: &Plan) -> String {
    let mut ir = String::new();
    table(&mut ir, "transitions", "i16", plan.rows());
    table(&mut ir, "winners", "i64", plan.results());
    // Cuts start at zero. Only a Rust char or a generated decimal scalar
    // reaches step. Each successor was interned before table publication.
    ir.push_str("define internal i32 @step(i32 %q, i32 %cp) {\nentry:\n");
    let mut col = "0".to_owned();
    for (i, cut) in plan.cuts().iter().enumerate().skip(1) {
        writeln!(ir, "  %ge{i} = icmp uge i32 %cp, {cut}").unwrap();
        writeln!(ir, "  %col{i} = select i1 %ge{i}, i32 {i}, i32 {col}").unwrap();
        col = format!("%col{i}");
    }
    writeln!(ir, "  %base = mul i32 %q, {}", plan.cuts().len()).unwrap();
    writeln!(ir, "  %index = add i32 %base, {col}").unwrap();
    ir.push_str("  %p = getelementptr i16, ptr @transitions, i32 %index
  %narrow = load i16, ptr %p, align 2
  %next = zext i16 %narrow to i32
  ret i32 %next
}
");
    let export = plan.export();
    let arg = if plan.literal().is_some() { "" } else { "i64 %n" };
    writeln!(ir, "define i64 @atto_regex_{export}({arg}) {{\nentry:").unwrap();
    let mut state = "0".to_owned();
    if let Some(s) = plan.literal() {
        for (i, cp) in s.chars().enumerate() {
            writeln!(ir, "  %q{i} = call i32 @step(i32 {state}, i32 {})", cp as u32).unwrap();
            state = format!("%q{i}");
        }
    } else {
        // Modular subtraction (no nsw) preserves |INT64_MIN| as unsigned.
        // Scan 19 positions, skipping leading zeros except for the units.
        ir.push_str("  %neg = icmp slt i64 %n, 0
  %absneg = sub i64 0, %n
  %mag = select i1 %neg, i64 %absneg, i64 %n
  %minus = call i32 @step(i32 0, i32 45)
  %start = select i1 %neg, i32 %minus, i32 0
  br label %digits
digits:
  %q = phi i32 [ %start, %entry ], [ %updated, %advance ]
  %divisor = phi i64 [ 1000000000000000000, %entry ], [ %smaller, %advance ]
  %last = icmp eq i64 %divisor, 1
  %started = icmp uge i64 %mag, %divisor
  %active = or i1 %last, %started
  br i1 %active, label %consume, label %advance
consume:
  %prefix = udiv i64 %mag, %divisor
  %digit = urem i64 %prefix, 10
  %d = trunc i64 %digit to i32
  %ascii = add i32 %d, 48
  %after = call i32 @step(i32 %q, i32 %ascii)
  br label %advance
advance:
  %updated = phi i32 [ %q, %digits ], [ %after, %consume ]
  %smaller = udiv i64 %divisor, 10
  br i1 %last, label %end, label %digits
end:
");
        state = "%updated".into();
    }
    writeln!(ir, "  %slot = getelementptr i64, ptr @winners, i32 {state}").unwrap();
    ir.push_str("  %answer = load i64, ptr %slot, align 8\n  ret i64 %answer\n}\n");
    if export == "main" {
        ir.push_str("define i32 @main() {
entry:
  %answer = call i64 @atto_regex_main()
  %code = trunc i64 %answer to i32
  ret i32 %code
}
");
    }
    ir
}
