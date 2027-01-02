use crate::reactive_plan::{parse_plan, Op};

pub fn compile(source: &str) -> Result<String, &'static str> {
    let plan = parse_plan(source)?;
    let mut ir = String::new();
    let mut lengths = vec![0; plan.strings.len()];
    for (text, &id) in &plan.strings {
        use std::fmt::Write;
        lengths[id as usize] = text.len();
        write!(
            ir,
            "@rx_text{id} = private constant [{} x i8] c\"",
            text.len() + 1
        )
        .unwrap();
        for byte in text.bytes() {
            write!(ir, "\\{byte:02X}").unwrap();
        }
        ir += "\\00\"\n";
    }
    ir.push_str(
        "declare void @rx_text_cell(ptr,i32,ptr,i32)
declare void @rx_text_set(ptr,i32,ptr,i32)
declare void @rx_text_equal(ptr,i32,i32,ptr,i32)
declare void @cell(ptr,i32,i64)
declare void @rx_sum(ptr,i32,i32,i32)
declare void @rx_notify(ptr,i32,i32)
declare void @rx_offset(ptr,i32,i32,i64)
declare void @product(ptr,i32,i32,i64)
declare void @choose_cell(ptr,i32,i32,i32,i32)
declare void @observe(ptr,i32,i32)
declare void @assign(ptr,i32,i64)
declare void @increase(ptr,i32,i64)
declare i64 @value(ptr,i32)
define i64 @atto_guest(ptr %g) {
",
    );

    let mut guards = Vec::new();
    for (i, op) in plan.ops.into_iter().enumerate() {
        ir += &match op {
            Op::Cell(d,v) if plan.text_slots.contains(&d) =>
                format!("  call void @rx_text_cell(ptr %g,i32 {d},ptr @rx_text{v},i32 {})\n", lengths[v as usize]),
            Op::Assign(d,v) if plan.text_slots.contains(&d) =>
                format!("  call void @rx_text_set(ptr %g,i32 {d},ptr @rx_text{v},i32 {})\n", lengths[v as usize]),
            Op::Equal(d,s,k) if plan.text_slots.contains(&s) =>
                format!("  call void @rx_text_equal(ptr %g,i32 {d},i32 {s},ptr @rx_text{k},i32 {})\n", lengths[k as usize]),
            Op::Cell(d, v) => format!("  call void @cell(ptr %g,i32 {d},i64 {v})\n"),
            Op::Equal(d,s,k) => format!("  %v{i} = call i64 @value(ptr %g,i32 {s})\n  %p{i} = icmp eq i64 %v{i}, {k}\n  %b{i} = zext i1 %p{i} to i64\n  call void @assign(ptr %g,i32 {d},i64 %b{i})\n"),
            Op::If(s,v) => {
                guards.push(i);
                format!("  %v{i} = call i64 @value(ptr %g,i32 {s})\n  %p{i} = icmp eq i64 %v{i}, {}\n  br i1 %p{i}, label %yes{i}, label %end{i}\nyes{i}:\n",i32::from(v))
            }
            Op::EndIf => {
                let start = guards.pop().ok_or("unbalanced reactive guard")?;
                format!("  br label %end{start}\nend{start}:\n")
            }
            Op::Choose(d, f, a, b) => {
                format!("  call void @choose_cell(ptr %g,i32 {d},i32 {f},i32 {a},i32 {b})\n")
            }
            Op::Sum(d, a, b) => format!("  call void @rx_sum(ptr %g,i32 {d},i32 {a},i32 {b})\n"),
            Op::Notify(s, d) => format!("  call void @rx_notify(ptr %g,i32 {s},i32 {d})\n"),
            Op::Offset(d, s, k) => {
                format!("  call void @rx_offset(ptr %g,i32 {d},i32 {s},i64 {k})\n")
            }
            Op::Product(d, s, k) => {
                format!("  call void @product(ptr %g,i32 {d},i32 {s},i64 {k})\n")
            }
            Op::Observe(s, d) => format!("  call void @observe(ptr %g,i32 {s},i32 {d})\n"),
            Op::Assign(d, v) => format!("  call void @assign(ptr %g,i32 {d},i64 {v})\n"),
            Op::Increase(d, v) => format!("  call void @increase(ptr %g,i32 {d},i64 {v})\n"),
            Op::Return(d) => format!("  %r = call i64 @value(ptr %g,i32 {d})\n  ret i64 %r\n}}\n"),
        };
    }
    if !guards.is_empty() {
        return Err("unclosed reactive guard");
    }
    Ok(ir)
}
