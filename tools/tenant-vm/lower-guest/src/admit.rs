//! What a Wasm module must look like before anything else touches it. Checks the structure that the lowering depends on.
//! Whether the instructions are valid is wasm2c's job after this.
use crate::{interface, refuse, Refused};
use std::collections::{BTreeMap, BTreeSet};

const WASM_MAGIC: &[u8] = b"\0asm\x01\0\0\0";
pub const PAGE: u64 = 65536;
const FUNCREF: u8 = 0x70;
/// i32, i64, f32, f64. No v128, no references.
const VALUE_TYPES: [u8; 4] = [0x7F, 0x7E, 0x7D, 0x7C];
const I32: u8 = 0x7F;
const I64: u8 = 0x7E;

// Lowering time grows much faster than module size: a 2 MiB module with large functions took clang -O2 4m37s, so module
// and function sizes are bounded, not just the clock.
pub const MAX_MODULE_BYTES: usize = 1 << 20;
const MAX_FUNCTIONS: u32 = 20000;
const MAX_FUNCTION_BYTES: u32 = 128 << 10;
const MAX_LOCALS: u64 = 4096;
const MAX_TABLE_SLOTS: u32 = 4096;
const MAX_GLOBALS: u32 = 1024;

/// The only functions a module may import, each with exactly this signature. The adapter defines them for this signature,
/// and C linking would not notice a module that declared another.
pub const HOST_IMPORTS: [(&str, &[u8], &[u8]); 5] = [
    ("oreslang_vm_spawn", &[I64], &[I64]),
    ("oreslang_vm_send", &[I64, I64], &[]),
    ("oreslang_vm_stop", &[I64], &[]),
    ("atto_vm_send", &[I64, I32, I32], &[I32]),
    ("atto_vm_stop", &[I64], &[I32]),
];

#[derive(Debug)]
pub struct Report {
    pub table_slots: u32,
    pub functions: u32,
    pub exports: BTreeSet<String>,
    /// What the module says about its actors. Not checked here.
    pub actors: Option<String>,
}
impl Report {
    pub fn require(&self, exports: &[String]) -> Result<(), Refused> {
        let missing: Vec<&str> =
            exports.iter().filter(|name| !self.exports.contains(*name)).map(String::as_str).collect();
        if missing.is_empty() {
            return Ok(());
        }
        refuse(format!("missing required exports: {}", missing.join(", ")))
    }
}

/// Every read is checked against `end`, which never goes past the end of the data.
struct Reader<'a> {
    data: &'a [u8],
}
impl<'a> Reader<'a> {
    fn byte(&mut self) -> Result<u8, Refused> {
        Ok(self.bytes(1)?[0])
    }

    fn bytes(&mut self, count: u32) -> Result<&'a [u8], Refused> {
        if count as usize > self.data.len() {
            return refuse("truncated module");
        }
        let (taken, rest) = self.data.split_at(count as usize);
        self.data = rest;
        Ok(taken)
    }

    fn u32(&mut self) -> Result<u32, Refused> {
        let mut result = 0u64;
        for shift in [0, 7, 14, 21, 28] {
            let byte = self.byte()?;
            result |= u64::from(byte & 0x7F) << shift;
            if byte & 0x80 == 0 {
                return u32::try_from(result).or_else(|_| refuse("LEB128 value out of range"));
            }
        }
        refuse("LEB128 value too long")
    }

    fn name(&mut self) -> Result<&'a str, Refused> {
        let length = self.u32()?;
        std::str::from_utf8(self.bytes(length)?).or_else(|_| refuse("name is not UTF-8"))
    }

    /// A part with its own length in front, such as a section.
    fn part(&mut self, what: &str) -> Result<(u32, Reader<'a>), Refused> {
        let size = self.u32()?;
        match self.bytes(size) {
            Ok(data) => Ok((size, Reader { data })),
            Err(_) => refuse(format!("{what} runs past the end of what holds it")),
        }
    }

    fn limits(&mut self, what: &str) -> Result<(u32, Option<u32>), Refused> {
        let flags = self.byte()?;
        if flags > 1 {
            // Bit 1 is shared memory, bit 2 is 64-bit addressing. Either would break the addressing rule.
            return refuse(format!("{what}: limits flags {flags:#x} are not allowed (shared or 64-bit)"));
        }
        let minimum = self.u32()?;
        Ok((minimum, if flags == 1 { Some(self.u32()?) } else { None }))
    }
}

/// The order Wasm requires, with data count (12) between element (9) and code (10). Nothing else is allowed: no start
/// function, no tags, nothing newer.
fn section_order(section: u8) -> Option<u8> {
    Some(match section {
        1..=7 => section,
        9 => 8,
        12 => 9,
        10 | 11 => section,
        _ => return None,
    })
}

pub fn admit(data: &[u8], memory_bytes: u64) -> Result<Report, Refused> {
    if data.len() > MAX_MODULE_BYTES {
        return refuse(format!("module is {} bytes, limit {MAX_MODULE_BYTES}", data.len()));
    }
    let Some(rest) = data.strip_prefix(WASM_MAGIC) else {
        return refuse("not a Wasm 1.0 binary");
    };
    let mut module = Reader { data: rest };
    let mut last_order = 0;
    let mut memory_imported = false;
    let (mut table_slots, mut functions, mut bodies) = (0, 0, 0);
    let mut types: Vec<(&[u8], &[u8])> = Vec::new();
    let mut imported = BTreeSet::new();
    let mut exports = BTreeMap::new();
    let mut actors = None;
    while !module.data.is_empty() {
        let section = module.byte()?;
        let (_, mut body) = module.part("section")?;
        if section == 0 {
            if body.name()? == interface::SECTION {
                let text = std::str::from_utf8(body.data).or_else(|_| refuse("the actors' section is not UTF-8"))?;
                if actors.replace(text.to_string()).is_some() {
                    return refuse("more than one section about the actors");
                }
            }
            continue;
        }
        let Some(order) = section_order(section) else {
            return refuse(format!("section {section} is not allowed"));
        };
        if order <= last_order {
            return refuse(format!("section {section} is duplicated or out of order"));
        }
        last_order = order;
        match section {
            1 => {
                for _ in 0..body.u32()? {
                    if body.byte()? != 0x60 {
                        return refuse("a type that is not a function type");
                    }
                    let length = body.u32()?;
                    let parameters = body.bytes(length)?;
                    let length = body.u32()?;
                    types.push((parameters, body.bytes(length)?));
                }
            }
            2 => {
                for _ in 0..body.u32()? {
                    let (from, name, kind) = (body.name()?, body.name()?, body.byte()?);
                    let host = HOST_IMPORTS.iter().find(|import| import.0 == name);
                    if let ("env", 0, Some((_, parameters, results))) = (from, kind, host) {
                        if types.get(body.u32()? as usize) != Some(&(*parameters, *results)) {
                            return refuse(format!("import {name} does not have its required signature"));
                        }
                        if !imported.insert(name) {
                            return refuse(format!("duplicate import {name}"));
                        }
                        continue;
                    }
                    if (from, name, kind) != ("env", "memory", 2) {
                        return refuse(format!("import {from}.{name} of kind {kind} is not allowed"));
                    }
                    if memory_imported {
                        return refuse("more than one memory");
                    }
                    let (minimum, maximum) = body.limits("memory")?;
                    let needs = u64::from(minimum) * PAGE;
                    if needs > memory_bytes {
                        return refuse(format!("memory needs {needs} bytes, this build gives an actor {memory_bytes}"));
                    }
                    if maximum.is_some_and(|maximum| u64::from(maximum) * PAGE > memory_bytes) {
                        return refuse("declared memory maximum exceeds what this build gives an actor");
                    }
                    memory_imported = true;
                }
            }
            3 => {
                functions = body.u32()?;
                if functions > MAX_FUNCTIONS {
                    return refuse(format!("{functions} functions, limit {MAX_FUNCTIONS}"));
                }
            }
            4 => {
                let count = body.u32()?;
                if count > 1 {
                    return refuse("more than one table");
                }
                if count == 1 {
                    if body.byte()? != FUNCREF {
                        return refuse("table of something other than funcref");
                    }
                    let (minimum, maximum) = body.limits("table")?;
                    if maximum != Some(minimum) {
                        return refuse("table must have a fixed size, nothing here can grow it");
                    }
                    if minimum > MAX_TABLE_SLOTS {
                        return refuse(format!("table of {minimum} slots, limit {MAX_TABLE_SLOTS}"));
                    }
                    table_slots = minimum;
                }
            }
            // Linear memory must be the actor's region, which only an import can make it.
            5 if body.u32()? != 0 => return refuse("module defines its own memory; it must import env.memory"),
            6 => {
                let count = body.u32()?;
                if count > MAX_GLOBALS {
                    return refuse(format!("{count} globals, limit {MAX_GLOBALS}"));
                }
            }
            7 => {
                for _ in 0..body.u32()? {
                    let (name, kind, index) = (body.name()?, body.byte()?, body.u32()?);
                    if kind != 0 {
                        return refuse(format!("export {name} of kind {kind}: only functions may be exported"));
                    }
                    if exports.insert(name.to_string(), index).is_some() {
                        return refuse(format!("duplicate export {name}"));
                    }
                }
            }
            10 => {
                bodies = body.u32()?;
                if bodies != functions {
                    return refuse("code and function sections disagree");
                }
                for _ in 0..bodies {
                    let (size, mut code) = body.part("function")?;
                    if size > MAX_FUNCTION_BYTES {
                        return refuse(format!("function body of {size} bytes, limit {MAX_FUNCTION_BYTES}"));
                    }
                    let mut locals = 0;
                    for _ in 0..code.u32()? {
                        locals += u64::from(code.u32()?);
                        if !VALUE_TYPES.contains(&code.byte()?) {
                            return refuse("local of a type this build does not allow");
                        }
                        if locals > MAX_LOCALS {
                            return refuse(format!("more than {MAX_LOCALS} locals in one function"));
                        }
                    }
                }
            }
            _ => {}
        }
    }
    if bodies != functions {
        return refuse("functions without code");
    }
    if !memory_imported {
        return refuse("module does not import env.memory");
    }
    Ok(Report { table_slots, functions, exports: exports.into_keys().collect(), actors })
}

#[cfg(test)]
mod tests {
    use super::*;

    const HEADER: &[u8] = WASM_MAGIC;

    fn section(id: u8, payload: &[u8]) -> Vec<u8> {
        let mut out = vec![id, u8::try_from(payload.len()).unwrap()];
        assert!(payload.len() < 128);
        out.extend(payload);
        out
    }
    fn module(sections: &[Vec<u8>]) -> Vec<u8> {
        [HEADER.to_vec(), sections.concat()].concat()
    }
    fn memory(limits: &[u8]) -> Vec<u8> {
        section(2, &[b"\x01\x03env\x06memory\x02", limits].concat())
    }
    fn refusal(data: &[u8]) -> String {
        admit(data, 2 * PAGE).expect_err("was admitted").0
    }

    #[test]
    fn admits_a_module_that_only_imports_its_memory() {
        let report = admit(&module(&[memory(&[1, 2, 2])]), 2 * PAGE).unwrap();
        assert_eq!((report.table_slots, report.functions, report.exports.len()), (0, 0, 0));
        assert!(report.actors.is_none() && report.require(&["turn".into()]).is_err());
    }

    #[test]
    fn finds_what_a_module_says_about_its_actors() {
        let note = |text: &[u8]| section(0, &[b"\x15atto.tenant.actors.v1", text].concat());
        let with = |notes: &[Vec<u8>]| module(&[&[memory(&[1, 2, 2])], notes].concat());
        let report = admit(&with(&[section(0, b"\x04name!"), note(b"hi")]), 2 * PAGE).unwrap();
        assert_eq!(report.actors.as_deref(), Some("hi"));
        assert!(refusal(&with(&[note(b"hi"), note(b"hi")])).contains("more than one section"));
        assert!(refusal(&with(&[note(b"\xff")])).contains("not UTF-8"));
    }

    /// Hand-assembled, so that no text assembler decides whether the attack gets as far as this.
    #[test]
    fn refuses_what_would_break_the_addressing_rule() {
        let two = [&b"\x02"[..], &b"\x03env\x06memory\x02\x00\x02".repeat(2)].concat();
        let cases: [(&[u8], &str); 20] = [
            (b"", "not a Wasm"),
            (b"\x7fELF\x02\x01\x01\0", "not a Wasm"),
            (b"\0asm\x02\0\0\0", "not a Wasm"),
            (HEADER, "does not import env.memory"),
            (&module(&[memory(&[4, 2])]), "limits flags 0x4"),
            (&module(&[memory(&[5, 2, 2])]), "limits flags 0x5"),
            (&module(&[memory(&[3, 2, 2])]), "limits flags 0x3"),
            (&module(&[memory(&[8, 2])]), "limits flags 0x8"),
            (&module(&[memory(&[0, 3])]), "memory needs 196608"),
            (&module(&[memory(&[1, 2, 0x80, 0x80, 4])]), "declared memory maximum"),
            (&module(&[section(2, &two)]), "more than one memory"),
            (&module(&[vec![1, 0x7F]]), "section runs past"),
            (&module(&[vec![1, 0xFF, 0x7F]]), "section runs past"),
            (&module(&[vec![1, 0x80, 0x80, 0x80, 0x80, 0x80, 1]]), "too long"),
            (&module(&[vec![1, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F]]), "out of range"),
            (&module(&[section(13, &[0])]), "section 13 is not allowed"),
            (&module(&[section(8, &[0])]), "section 8 is not allowed"),
            (&module(&[section(1, &[0]), section(1, &[0])]), "duplicated or out of order"),
            (&module(&[section(3, &[0]), section(1, &[0])]), "duplicated or out of order"),
            (&module(&[memory(&[1, 2, 2]), section(3, &[1, 0])]), "functions without code"),
        ];
        for (data, want) in cases {
            let got = refusal(data);
            assert!(got.contains(want), "{data:?}: {got}, want {want}");
        }
    }

    #[test]
    fn no_truncation_of_a_module_panics() {
        let type_ = section(1, &[2, 0x60, 1, I64, 1, I64, 0x60, 0, 0]);
        let import = section(2, b"\x02\x03env\x11oreslang_vm_spawn\x00\x00\x03env\x06memory\x02\x01\x02\x02");
        let whole = module(&[
            type_,
            import,
            section(3, &[1, 1]),
            section(4, &[1, FUNCREF, 1, 1, 1]),
            section(7, &[1, 1, b'f', 0, 1]),
            section(10, &[1, 4, 1, 1, I64, 0x0B]),
        ]);
        let report = admit(&whole, 2 * PAGE).unwrap();
        assert_eq!((report.table_slots, report.functions), (1, 1));
        report.require(&["f".into()]).unwrap();
        for length in 0..whole.len() {
            let _ = admit(&whole[..length], 2 * PAGE);
        }
        for at in 0..whole.len() {
            for value in 0..=255 {
                let mut changed = whole.clone();
                changed[at] = value;
                let _ = admit(&changed, 2 * PAGE);
            }
        }
    }
}
