//! Reads the finished library's machine code again, and refuses it if the compiler left out what the guest must have.
//!
//! - No instruction of tenant code talks to the kernel, reads a clock, empties a cache or changes who may read what.
//! - Each indirect call and jump of tenant code goes to a target that went through the clamp in `guest_speculation.h`,
//!   on every way there. So a check that the CPU mispredicts can not send it anywhere.
//!
//! This is a second look at what a trusted compiler made, not a proof about code from elsewhere. It finds a clamp that an
//! optimizer removed, moved or never got to see. It says nothing yet about the addresses of loads and stores.
use crate::{refuse, Refused};
use std::collections::{HashMap, HashSet};

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Cpu {
    Arm64,
    X86,
}
pub const CPU: Cpu = if cfg!(target_arch = "aarch64") { Cpu::Arm64 } else { Cpu::X86 };

/// What is known about a register. `Half` is the clamp's first part: on arm64 the selected target, which the CPU may still
/// predict until the barrier, and on x86-64 the mask, before it is applied.
#[derive(Clone, Copy, PartialEq, PartialOrd, Debug)]
enum Known {
    Half,
    Target,
}
/// By register number. What is not there may be anything.
type State = Vec<(u8, Known)>;

struct Instruction<'a> {
    at: u64,
    name: &'a str,
    operands: Vec<&'a str>,
    /// Where a direct branch goes, and the function that the disassembler says is there.
    to: Option<(u64, &'a str)>,
}
struct Function<'a> {
    name: &'a str,
    code: Vec<Instruction<'a>>,
}

/// From outside in: registers by their number, with all names of their parts.
fn register(cpu: Cpu, name: &str) -> Option<u8> {
    if cpu == Cpu::Arm64 {
        let number = name.strip_prefix('x').or_else(|| name.strip_prefix('w'))?;
        return number.parse().ok().filter(|n| *n < 31);
    }
    const OLD: [&str; 8] = ["ax", "cx", "dx", "bx", "sp", "bp", "si", "di"];
    let name = name.strip_prefix('%')?;
    if let Some(number) =
        name.strip_prefix('r').and_then(|rest| rest.trim_end_matches(['d', 'w', 'b', 'l']).parse().ok())
    {
        return (8..16).contains(&number).then_some(number);
    }
    let low = name.len() == 2 && (name.ends_with('l') || name.ends_with('h')) && "abcd".contains(&name[..1]);
    let at = if low {
        OLD.iter().position(|old| **old == format!("{}x", &name[..1]))
    } else {
        let short = name.trim_start_matches(['r', 'e']).trim_end_matches('l');
        OLD.iter().position(|old| *old == short)
    };
    at.map(|n| n as u8)
}
fn registers(cpu: Cpu, text: &str) -> impl Iterator<Item = u8> + '_ {
    let part = move |c: char| !(c.is_ascii_alphanumeric() || (cpu == Cpu::X86 && c == '%'));
    text.split(part).filter_map(move |word| register(cpu, word))
}

/// At the commas that are not in brackets.
fn split_operands(text: &str) -> Vec<&str> {
    let (mut out, mut depth, mut start) = (Vec::new(), 0, 0);
    for (at, c) in text.char_indices() {
        match c {
            '(' | '[' | '{' => depth += 1,
            ')' | ']' | '}' => depth -= 1,
            ',' if depth == 0 => {
                out.push(text[start..at].trim());
                start = at + 1;
            }
            _ => {}
        }
    }
    if !text[start..].trim().is_empty() {
        out.push(text[start..].trim());
    }
    out
}

fn hexadecimal(text: &str) -> Option<u64> {
    u64::from_str_radix(text.strip_prefix("0x").unwrap_or(text), 16).ok()
}

/// Prefixes that are words of their own before the instruction.
const PREFIXES: [&str; 14] =
    ["lock", "rep", "repz", "repnz", "repe", "repne", "notrack", "bnd", "data16", "data32", "cs", "ds", "es", "ss"];

fn read<'a>(cpu: Cpu, listing: &'a str) -> Result<Vec<Function<'a>>, Refused> {
    let mut functions: Vec<Function> = Vec::new();
    let mut code = false; // in a section that the compilers fill. The others hold the linker's and the C library's own
    for line in listing.lines() {
        if let Some(section) = line.strip_prefix("Disassembly of section ") {
            let name = section.trim_end_matches(':');
            code = name == "__TEXT,__text" || name == ".text" || name.starts_with(".text.");
            continue;
        }
        let trimmed = line.trim();
        if !code || trimmed.is_empty() || trimmed == "..." {
            continue;
        }
        let Some((address, rest)) = trimmed.split_once(|c: char| !c.is_ascii_hexdigit()) else {
            return refuse(format!("cannot read the disassembly: {trimmed}"));
        };
        let Some(at) = hexadecimal(address) else {
            return refuse(format!("cannot read the disassembly: {trimmed}"));
        };
        if let Some(name) = rest.strip_prefix('<').and_then(|rest| rest.strip_suffix(">:")) {
            functions.push(Function { name: name.strip_prefix('_').unwrap_or(name), code: Vec::new() });
            continue;
        }
        let comment = if cpu == Cpu::Arm64 { rest.find(['/', ';']) } else { rest.find(" #") };
        let mut text = rest[..comment.unwrap_or(rest.len())].trim();
        loop {
            let (word, after) = text.split_once(char::is_whitespace).unwrap_or((text, ""));
            if cpu != Cpu::X86 || !PREFIXES.contains(&word) || after.is_empty() {
                break;
            }
            text = after.trim();
        }
        let (name, after) = text.split_once(char::is_whitespace).unwrap_or((text, ""));
        let (operands, label) = after.split_once('<').unwrap_or((after, ""));
        let operands = split_operands(operands);
        let to = branches(cpu, name)
            .then(|| operands.last().and_then(|operand| hexadecimal(operand)))
            .flatten()
            .map(|to| (to, label.trim_end_matches('>')));
        match functions.last_mut() {
            Some(function) => function.code.push(Instruction { at, name, operands, to }),
            None => return refuse("the disassembly has code outside of a function"),
        }
    }
    if functions.is_empty() {
        return refuse("the disassembly has no functions");
    }
    Ok(functions)
}

fn branches(cpu: Cpu, name: &str) -> bool {
    match cpu {
        Cpu::Arm64 => name == "b" || name.starts_with("b.") || ["bl", "cbz", "cbnz", "tbz", "tbnz"].contains(&name),
        Cpu::X86 => name.starts_with('j') || name.starts_with("call") || name.starts_with("loop"),
    }
}
fn calls(name: &str) -> bool {
    name.starts_with("call") || name.starts_with("bl") // bl, blr and the forms with a signature
}
fn ends(cpu: Cpu, name: &str) -> bool {
    match cpu {
        Cpu::Arm64 => name == "b" || name.starts_with("br") || name.starts_with("ret") || name == "udf",
        Cpu::X86 => name.starts_with("jmp") || name.starts_with("ret") || name.starts_with("ud2"),
    }
}

/// Nothing that a compiler makes of Wasm needs these.
fn forbidden(cpu: Cpu, instruction: &Instruction) -> bool {
    let name = instruction.name;
    let starts = |list: &[&str]| list.iter().any(|start| name.starts_with(start));
    match cpu {
        Cpu::Arm64 => {
            const NAMES: [&str; 17] = [
                "svc", "hvc", "smc", "mrs", "msr", "mrrs", "msrr", "sys", "sysl", "dc", "ic", "at", "tlbi", "eret",
                "wfi", "wfe", "hlt",
            ];
            NAMES.contains(&name) || starts(&[".", "<", "(", "wfit", "wfet", "sysp", "dcps", "drps", "ereta"])
        }
        Cpu::X86 => {
            const NAMES: [&str; 14] =
                ["int", "int1", "into", "in", "inb", "inw", "inl", "out", "outb", "outw", "outl", "hlt", "cli", "sti"];
            let begins = [
                ".", "(", "<", "syscall", "sysenter", "sysexit", "sysret", "rdtsc", "rdpmc", "rdmsr", "wrmsr",
                "rdpkru", "wrpkru", "rdpid", "xsave", "xrstor", "xsetbv", "xgetbv", "clflush", "clwb", "cldemote",
                "invd", "wbinvd", "wbnoinvd", "invlpg", "invpcid", "rdfsbase", "rdgsbase", "wrfsbase", "wrgsbase",
                "swapgs", "vmcall", "vmfunc", "vmmcall", "enclu", "encls", "lgdt", "lidt", "lldt", "ltr", "lmsw",
                "monitor", "mwait", "umonitor", "umwait", "tpause", "xbegin", "xend", "xabort", "lcall", "ljmp",
                "lret", "iret", "cpuid", "ins", "outs",
            ];
            let found = NAMES.contains(&name) || (starts(&begins) && !starts(&["insert"]));
            // Thread-local storage of the host, and the jump into 32-bit code.
            found || instruction.operands.iter().any(|operand| operand.contains("%fs:") || operand.contains("%gs:"))
        }
    }
}

/// The register that an indirect call or jump takes its target from. None inside if it is not a plain register.
fn indirect(cpu: Cpu, instruction: &Instruction) -> Option<Option<u8>> {
    let first = instruction.operands.first().copied().unwrap_or("");
    match cpu {
        Cpu::Arm64 => match instruction.name {
            "br" | "blr" => Some(register(cpu, first)),
            "ret" if first.is_empty() || first == "x30" => None,
            name if name.starts_with("br") && name != "brk" || name.starts_with("blr") || name == "ret" => Some(None),
            _ => None,
        },
        Cpu::X86 => {
            let target = first.strip_prefix('*')?;
            Some(register(cpu, target).filter(|_| target.starts_with('%')))
        }
    }
}

fn known(state: &State, register: Option<u8>) -> Option<Known> {
    state.iter().find(|known| Some(known.0) == register).map(|known| known.1)
}
fn learn(state: &mut State, register: Option<u8>, what: Option<Known>) {
    state.retain(|known| Some(known.0) != register);
    if let (Some(register), Some(what)) = (register, what) {
        state.push((register, what));
    }
}

/// Whether an x86-64 instruction changes registers that it does not mention.
fn changes_others(name: &str) -> bool {
    ["movsb", "movsw", "movsl", "movsq"].contains(&name) // the string ones. movsd and movslq are others
        || ["mul", "imul", "div", "idiv", "cltd", "cltq", "cqto", "cwtl", "cwtd", "cbtw", "cmpxchg", "stos", "lods", "scas", "xlat"]
            .iter()
            .any(|start| name.starts_with(start))
}

/// What is known after the instruction. Whatever it mentions is forgotten, unless it is known to only read it.
fn step(cpu: Cpu, before: Option<&Instruction>, instruction: &Instruction, state: &mut State) {
    let operand = |n: usize| instruction.operands.get(n).copied().unwrap_or("");
    let whole = |n: usize| register(cpu, operand(n)).filter(|_| operand(n).starts_with(['x', '%']));
    if calls(instruction.name) {
        return state.clear();
    }
    match cpu {
        Cpu::Arm64 => {
            let compared = before.is_some_and(|before| {
                before.name == "cmp"
                    && matches!(before.operands.get(1), Some(&("#0" | "#0x0")))
                    && before.operands[0].starts_with('x')
            });
            match instruction.name {
                "csel" if compared && operand(2) == "xzr" && operand(3) == "eq" && operand(0).starts_with('x') => {
                    return learn(state, whole(0), Some(Known::Half));
                }
                "csdb" => return state.iter_mut().for_each(|known| known.1 = Known::Target),
                "hint" if ["#20", "#0x14"].contains(&operand(0)) => {
                    return state.iter_mut().for_each(|known| known.1 = Known::Target);
                }
                "mov" if operand(0).starts_with('x') => {
                    let what = known(state, whole(1));
                    return learn(state, whole(0), what);
                }
                "cbz" | "cbnz" | "tbz" | "tbnz" | "cmp" | "cmn" | "tst" => return,
                _ => {}
            }
        }
        Cpu::X86 => {
            let compared = before.is_some_and(|before| {
                before.name.starts_with("cmp") && matches!(before.operands.first(), Some(&("$0x1" | "$1")))
            });
            let wide = operand(1).starts_with("%r") && !operand(1).ends_with(['d', 'w', 'b']);
            match instruction.name {
                "sbb" | "sbbq" if compared && wide && operand(0) == operand(1) => {
                    return learn(state, whole(1), Some(Known::Half));
                }
                "mov" | "movq" if wide && operand(0).starts_with("%r") => {
                    let what = known(state, whole(0));
                    return learn(state, whole(1), what);
                }
                // The mask may be either of the two, and the other one is the target, here or in memory.
                "and" | "andq" if wide => {
                    let mask = operand(0).starts_with("%r") && known(state, whole(0)).is_some();
                    let what = (mask || known(state, whole(1)).is_some()).then_some(Known::Target);
                    return learn(state, whole(1), what);
                }
                name if name.starts_with("cmp") && !name.starts_with("cmpx") || name.starts_with("test") => return,
                name if changes_others(name) => return state.clear(),
                _ => {}
            }
        }
    }
    let mentioned: Vec<u8> = instruction.operands.iter().flat_map(|operand| registers(cpu, operand)).collect();
    state.retain(|known| !mentioned.contains(&known.0));
}

/// Only what holds on both ways. Returns whether that is less than before.
fn join(into: &mut Option<State>, from: &State) -> bool {
    let Some(old) = into else {
        *into = Some(from.clone());
        return true;
    };
    let mut less = false;
    old.retain_mut(|entry| match known(from, Some(entry.0)) {
        Some(what) => {
            less |= what < entry.1;
            entry.1 = if what < entry.1 { what } else { entry.1 };
            true
        }
        None => {
            less = true;
            false
        }
    });
    less
}

/// Each indirect call or jump of the function that may go to a target nobody checked.
fn unproven(cpu: Cpu, function: &Function, entered: &HashSet<u64>) -> Option<u64> {
    let code = &function.code;
    if !code.iter().any(|instruction| indirect(cpu, instruction).is_some()) {
        return None;
    }
    let places: HashMap<u64, usize> = code.iter().enumerate().map(|(i, instruction)| (instruction.at, i)).collect();
    let mut states: Vec<Option<State>> = vec![None; code.len()];
    // Code that nothing seems to reach is looked at as well, because somebody might.
    let reached: HashSet<u64> = code.iter().filter_map(|instruction| instruction.to).map(|(to, _)| to).collect();
    let mut work = Vec::new();
    for (i, instruction) in code.iter().enumerate() {
        let follows = i > 0 && !ends(cpu, code[i - 1].name);
        if i == 0 || entered.contains(&instruction.at) || (!follows && !reached.contains(&instruction.at)) {
            states[i] = Some(State::new());
            work.push(i);
        }
    }
    while let Some(i) = work.pop() {
        let Some(mut state) = states[i].clone() else { continue };
        // The clamp is a comparison and what follows from it. Whoever jumps in between has not compared.
        let alone = reached.contains(&code[i].at) || entered.contains(&code[i].at);
        step(cpu, i.checked_sub(1).filter(|_| !alone).map(|before| &code[before]), &code[i], &mut state);
        let jump = code[i].to.filter(|_| !calls(code[i].name)).and_then(|(to, _)| places.get(&to).copied());
        let next = (!ends(cpu, code[i].name) && i + 1 < code.len()).then_some(i + 1);
        for to in jump.into_iter().chain(next) {
            if join(&mut states[to], &state) {
                work.push(to);
            }
        }
    }
    code.iter().zip(&states).find_map(|(instruction, state)| {
        let target = indirect(cpu, instruction)?;
        // Without a state it is in a loop that nothing enters.
        let proven =
            target.is_some() && state.as_ref().is_some_and(|state| known(state, target) == Some(Known::Target));
        (!proven).then_some(instruction.at)
    })
}

/// `listing` is the library's disassembly. `trusted` are the functions that are not the tenant's: the adapter, which calls
/// the host through its table, and what the C library puts into each library. Any other function counts as the tenant's.
pub fn check(cpu: Cpu, listing: &str, trusted: &HashSet<&str>, clamped: bool) -> Result<(), Refused> {
    let functions = read(cpu, listing)?;
    // A cold part may jump back into the middle of its function. Nothing is known there.
    let entered: HashSet<u64> = functions
        .iter()
        .flat_map(|function| {
            let own = function.code.first().map_or(0, |i| i.at)..=function.code.last().map_or(0, |i| i.at);
            function.code.iter().filter_map(|i| i.to).map(|(to, _)| to).filter(move |to| !own.contains(to))
        })
        .collect();
    let mut tenants = 0;
    for function in &functions {
        if trusted.contains(function.name) {
            continue;
        }
        tenants += 1;
        if let Some(found) = function.code.iter().find(|instruction| forbidden(cpu, instruction)) {
            let text = format!("{} {}", found.name, found.operands.join(", "));
            return refuse(format!(
                "lowered code has an instruction it must not: {} in {}",
                text.trim(),
                function.name
            ));
        }
        if let Some(at) = clamped.then(|| unproven(cpu, function, &entered)).flatten() {
            return refuse(format!("an indirect call without its clamp, at {at:x} in {}", function.name));
        }
    }
    if tenants == 0 {
        return refuse("found no lowered code to check");
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A listing with one function of the tenant. Each line is `address instruction`.
    fn listing(lines: &str) -> String {
        let lines: String = lines.trim().lines().map(|line| line.trim().replacen(' ', ":\t", 1) + "\n").collect();
        format!("\nguest.so:     file format\n\n\nDisassembly of section .text:\n\n0000000000000000 <w2c_guest_f0>:\n{lines}")
    }
    fn said(cpu: Cpu, lines: &str) -> String {
        check(cpu, &listing(lines), &HashSet::new(), true).err().map_or("fine".into(), |refused| refused.0)
    }
    const NO_CLAMP: &str = "an indirect call without its clamp";

    const ARM: &str = "0 ldr x9, [x8, #0x10]
        4 cmp x10, #0x0
        8 csel x9, x9, xzr, eq
        c hint #0x14
        10 mov x3, x9
        14 mov w0, w19
        18 ldr x1, [x20, x8]                  // #8
        1c blr x3
        20 ret";
    const X86: &str = "0 mov 0x8(%rdx,%rcx,1),%rsi
        4 cmp $0x1,%rdi
        8 sbb %rax,%rax
        c and %rsi,%rax
        10 movsd 0x10(%rsp),%xmm0        # 1ca0 <x>
        14 mov %rax,%r11
        18 mov %r12d,%esi
        1c call *%r11
        20 ret";

    #[test]
    fn finds_the_clamp() {
        assert_eq!(said(Cpu::Arm64, ARM), "fine");
        assert_eq!(said(Cpu::Arm64, &ARM.replace("hint #0x14", "csdb").replace("#0x0", "#0")), "fine");
        assert_eq!(said(Cpu::Arm64, &ARM.replace("blr", "br")), "fine");
        assert_eq!(said(Cpu::X86, X86), "fine");
        assert_eq!(said(Cpu::X86, &X86.replace("and %rsi,%rax", "and 0x8(%rdx,%rcx,1),%rax")), "fine");
        assert_eq!(said(Cpu::X86, &X86.replace("call *", "notrack jmp *")), "fine");
        let llvm = X86
            .replace("sbb", "sbbq")
            .replace("cmp ", "cmpq ")
            .replace("and ", "andq ")
            .replace("mov ", "movq ")
            .replace("call", "callq");
        assert_eq!(said(Cpu::X86, &llvm.replace("movq %r12d", "movl %r12d")), "fine");
    }

    #[test]
    fn notices_each_part_that_is_missing() {
        for (from, to) in [
            ("csel x9, x9, xzr, eq", "nop"),
            ("csel x9, x9, xzr, eq", "csel x9, x9, xzr, ne"),
            ("csel x9, x9, xzr, eq", "csel x9, x9, x8, eq"),
            ("csel x9, x9, xzr, eq", "csel x2, x9, xzr, eq"),
            ("cmp x10, #0x0", "cmp x10, #0x1"),
            ("cmp x10, #0x0", "nop"),
            ("hint #0x14", "hint #0x22"),
            ("mov x3, x9", "mov x3, x8"),
            ("mov w0, w19", "mov w3, w19"),
            ("mov w0, w19", "ldp x3, x4, [sp]"),
            ("mov w0, w19", "bl 100 <w2c_guest_f1>"),
            ("blr x3", "blr x4"),
            ("blr x3", "blraaz x3"),
            ("blr x3", "ret x3"),
        ] {
            assert!(ARM.contains(from));
            assert!(said(Cpu::Arm64, &ARM.replacen(from, to, 1)).starts_with(NO_CLAMP), "{from} -> {to}");
        }
        for (from, to) in [
            ("sbb %rax,%rax", "nop"),
            ("sbb %rax,%rax", "sbb %rbx,%rax"),
            ("sbb %rax,%rax", "sbb %eax,%eax"),
            ("cmp $0x1,%rdi", "cmp $0x2,%rdi"),
            ("and %rsi,%rax", "nop"),
            ("and %rsi,%rax", "or %rsi,%rax"),
            ("and %rsi,%rax", "and %esi,%eax"),
            ("mov %rax,%r11", "mov %eax,%r11d"),
            ("mov %r12d,%esi", "mov %r12b,%r11b"),
            ("mov %r12d,%esi", "call 100 <w2c_guest_f1>"),
            ("mov %r12d,%esi", "pop %r11"),
            ("mov %r12d,%esi", "rep movsb %ds:(%rsi),%es:(%rdi)"),
            ("call *%r11", "call *%rax\n 1e call *%r11"), // the first one may change it
            ("call *%r11", "call *0x8(%r11)"),
            ("call *%r11", "call *%r10"),
        ] {
            assert!(X86.contains(from));
            assert!(said(Cpu::X86, &X86.replacen(from, to, 1)).starts_with(NO_CLAMP), "{from} -> {to}");
        }
    }

    #[test]
    fn a_clamp_counts_only_if_every_way_has_it() {
        // Jumps over the clamp, into the middle of it, and back from behind the call.
        for to in ["8", "c", "10"] {
            let jump = format!("0 cbz x1, {to} <w2c_guest_f0+0x{to}>");
            assert!(
                said(Cpu::Arm64, &ARM.replace("0 ldr x9, [x8, #0x10]\n", &(jump + "\n"))).starts_with(NO_CLAMP),
                "{to}"
            );
        }
        let back = ARM.replace("20 ret", "20 cbnz x0, 14 <w2c_guest_f0+0x14>\n 24 ret");
        assert!(said(Cpu::Arm64, &back).starts_with(NO_CLAMP));
        assert_eq!(said(Cpu::Arm64, &back.replace("14 <w2c_guest_f0+0x14>", "0 <w2c_guest_f0>")), "fine");
        // From another function.
        let other = "\n0000000000000100 <w2c_guest_f0.cold>:\n 100:\tb\t10 <w2c_guest_f0+0x10>\n";
        let refused = check(Cpu::Arm64, &(listing(ARM) + other), &HashSet::new(), true);
        assert!(refused.is_err_and(|refused| refused.0.starts_with(NO_CLAMP)));
        // And code that nothing seems to reach.
        assert!(said(Cpu::Arm64, "0 ret\n 4 blr x0").starts_with(NO_CLAMP));
        assert!(said(Cpu::Arm64, "0 ret\n 4 blr x0\n 8 b 4 <w2c_guest_f0+0x4>").starts_with(NO_CLAMP));
    }

    #[test]
    fn refuses_instructions_that_no_guest_needs() {
        for bad in [
            "svc #0x0",
            "mrs x0, cntvct_el0",
            "mrs x0, TPIDR_EL0",
            "dc civac, x0",
            "msr daifset, #0x2",
            ".inst 0x1234 ; undefined",
            "<unknown>",
        ] {
            assert!(
                said(Cpu::Arm64, &format!("0 {bad}\n 4 ret")).starts_with("lowered code has an instruction"),
                "{bad}"
            );
        }
        for bad in [
            "syscall",
            "rdtscp",
            "lfence\n 4 rdtsc",
            "clflushopt (%rax)",
            "wrpkru",
            "xrstor (%rax)",
            "int $0x80",
            "mov %fs:0x28,%rax",
            "(bad)",
            "cpuid",
            "lock cs rdpmc",
        ] {
            assert!(
                said(Cpu::X86, &format!("0 {bad}\n 8 ret")).starts_with("lowered code has an instruction"),
                "{bad}"
            );
        }
        for good in ["brk #0x1", "hint #0x22", "ldapr w8, [x8]"] {
            assert_eq!(said(Cpu::Arm64, &format!("0 {good}\n 4 ret")), "fine");
        }
        for good in [
            "int3",
            "insertps $0x0,%xmm0,%xmm1",
            "cs nopw 0x0(%rax,%rax,1)",
            "ud2",
            "imul %rax,%rbx",
            "xorps %xmm0,%xmm0",
        ] {
            assert_eq!(said(Cpu::X86, &format!("0 {good}\n 8 ret")), "fine", "{good}");
        }
    }

    #[test]
    fn only_the_adapter_may_call_the_host() {
        let text = listing("0 blr x8\n 4 ret").replace("w2c_guest_f0", "wasm_rt_trap");
        assert!(check(Cpu::Arm64, &text, &HashSet::new(), true).is_err());
        let both = listing(ARM) + "\n0000000000000100 <wasm_rt_trap>:\n 100:\tblr\tx8\n";
        assert!(check(Cpu::Arm64, &both, &HashSet::from(["wasm_rt_trap"]), true).is_ok());
        // A library without any code of the tenant was not read right.
        assert!(check(Cpu::Arm64, &text, &HashSet::from(["wasm_rt_trap"]), true).is_err());
        assert!(check(Cpu::Arm64, "", &HashSet::new(), true).is_err());
        assert!(check(Cpu::Arm64, &listing("0 ret").replace("0:", "what"), &HashSet::new(), true).is_err());
    }

    #[test]
    fn knows_the_names_of_registers() {
        for (name, number) in [
            ("%rax", 0),
            ("%eax", 0),
            ("%al", 0),
            ("%ah", 0),
            ("%rsi", 6),
            ("%sil", 6),
            ("%dl", 2),
            ("%r8", 8),
            ("%r15b", 15),
            ("%r10d", 10),
            ("%bp", 5),
        ] {
            assert_eq!(register(Cpu::X86, name), Some(number), "{name}");
        }
        assert_eq!(register(Cpu::X86, "%xmm0"), None);
        assert_eq!(
            (register(Cpu::Arm64, "w30"), register(Cpu::Arm64, "xzr"), register(Cpu::Arm64, "sp")),
            (Some(30), None, None)
        );
    }
}
