//! Native hosted array target. Uses the shared frontend as a Rust library,
//! never guest Wasm, source rewriting, or untrusted serialized IR.
use atto_compiler::ast::{BinOp, Type};
use atto_compiler::check::{TE, TExpr, TStmt, TFunc, TProgram};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write;
use std::io::{Read as _, Write as _};
use std::path::Path;

type R<T> = Result<T, String>;
const ENV: &str = "ptr %heap, ptr %used, i64 %limit, ptr %status";
const LIMIT: usize = 8 << 20;

fn ty(t: Type) -> R<&'static str> {
    Ok(match t {
        Type::Int | Type::Class(_) | Type::OptionInt => "i64",
        Type::Float => "double",
        Type::Bool => "i1",
        Type::Void => "void",
        _ => return Err(format!("E_ARRAY_IR: unsupported type {t:?}")),
    })
}

#[derive(Default)]
struct Function {
    ir: String,
    current: String,
    next: usize,
    ended: bool,
    calls: BTreeSet<u32>,
    loops: Vec<(String, String)>,
}
impl Function {
    fn id(&mut self) -> String {
        self.next += 1;
        format!("t{}", self.next)
    }
    fn line(&mut self, s: impl std::fmt::Display) {
        writeln!(self.ir, "  {s}").unwrap();
    }
    fn value(&mut self, code: impl std::fmt::Display) -> String {
        let id = self.id();
        self.line(format!("%{id} = {code}"));
        format!("%{id}")
    }
    fn label(&mut self, id: &str) {
        writeln!(self.ir, "{id}:").unwrap();
        self.current = id.to_owned();
        self.ended = false;
    }
    fn jump(&mut self, to: &str) {
        if !self.ended { self.line(format!("br label %{to}")); }
        self.ended = true;
    }
    fn split(&mut self, cond: &str, yes: &str, no: &str) {
        self.line(format!("br i1 {cond}, label %{yes}, label %{no}"));
        self.ended = true;
    }
    fn guard(&mut self, valid: &str, code: i32) {
        let pass = self.id();
        let fail = self.id();
        self.split(valid, &pass, &fail);
        self.label(&fail);
        self.line(format!("store i32 {code}, ptr %status"));
        self.jump("fault");
        self.label(&pass);
    }
    fn after_call(&mut self) {
        let status = self.value("load i32, ptr %status");
        let ok = self.value(format!("icmp eq i32 {status}, 0"));
        let next = self.id();
        self.split(&ok, &next, "fault");
        self.label(&next);
    }
    fn reserve(&mut self, size: u32) -> String {
        let v = self.value(format!("call i64 @reserve(ptr %used, i64 %limit, ptr %status, i64 {size})"));
        self.after_call();
        v
    }
    fn field(&mut self, obj: &str, offset: u32) -> String {
        let address = self.value(format!("add i64 {obj}, {offset}"));
        self.value(format!("getelementptr i8, ptr %heap, i64 {address}"))
    }
    fn math(&mut self, op: &str, a: &str, b: &str) -> String {
        let pair = self.value(format!("call {{i64,i1}} @llvm.{op}.with.overflow.i64(i64 {a}, i64 {b})"));
        let bad = self.value(format!("extractvalue {{i64,i1}} {pair}, 1"));
        let ok = self.value(format!("xor i1 {bad}, true"));
        self.guard(&ok, 1);
        self.value(format!("extractvalue {{i64,i1}} {pair}, 0"))
    }
    fn binary(&mut self, op: BinOp, a: &TE, b: &TE) -> R<String> {
        use BinOp::*;
        if a.ty != b.ty { return Err("E_ARRAY_IR: mixed operands".into()); }
        let left = self.expr(a)?;
        let right = self.expr(b)?;
        let instr = match (a.ty, op) {
            (Type::Int, Add | Sub | Mul) => {
                let code = if op == Add { "sadd" } else if op == Sub { "ssub" } else { "smul" };
                return Ok(self.math(code, &left, &right));
            }
            (Type::Float, Add) => "fadd", (Type::Float, Sub) => "fsub",
            (Type::Float, Mul) => "fmul", (Type::Float, Div) => "fdiv",
            (Type::Float, Eq) => "fcmp oeq", (Type::Float, Ne) => "fcmp une",
            (Type::Float, Lt) => "fcmp olt", (Type::Float, Le) => "fcmp ole",
            (Type::Float, Gt) => "fcmp ogt", (Type::Float, Ge) => "fcmp oge",
            (Type::Int | Type::Bool, Eq) => "icmp eq", (Type::Int | Type::Bool, Ne) => "icmp ne",
            (Type::Int, Lt) => "icmp slt", (Type::Int, Le) => "icmp sle",
            (Type::Int, Gt) => "icmp sgt", (Type::Int, Ge) => "icmp sge",
            (Type::Bool, And) | (Type::Int, BitAnd) => "and",
            (Type::Bool, Or) | (Type::Int, BitOr) => "or",
            (Type::Bool, Xor) | (Type::Int, BitXor) => "xor",
            (Type::Int, Shl | AShr | LShr) => {
                let valid = self.value(format!("icmp ult i64 {right}, 64"));
                self.guard(&valid, 8);
                match op { Shl => "shl", AShr => "ashr", _ => "lshr" }
            }
            _ => return Err(format!("E_ARRAY_IR: unsupported {op:?}")),
        };
        Ok(self.value(format!("{instr} {} {left}, {right}", ty(a.ty)?)))
    }
    fn expr(&mut self, e: &TE) -> R<String> {
        use TExpr::*;
        let t = ty(e.ty)?;
        Ok(match &e.e {
            I64(n) => n.to_string(),
            F64(n) => format!("0x{:016X}", n.to_bits()),
            Bool(n) => n.to_string(),
            Local(i) => self.value(format!("load {t}, ptr %l{i}")),
            Bin(op, a, b) => self.binary(*op, a, b)?,
            Neg(a) => { let v = self.expr(a)?; self.math("ssub", "0", &v) }
            Not(a) => { let v = self.expr(a)?; self.value(format!("xor i1 {v}, true")) }
            FNeg(a) => { let v = self.expr(a)?; self.value(format!("fneg double {v}")) }
            IntToFloat(a) => { let v = self.expr(a)?; self.value(format!("sitofp i64 {v} to double")) }
            Ternary(test, yes, no) => {
                let cond = self.expr(test)?;
                let (a,b,end) = (self.id(), self.id(), self.id());
                self.split(&cond, &a, &b);
                self.label(&a);
                let x = self.expr(yes)?;
                let pred = self.current.clone();
                self.jump(&end);
                self.label(&b);
                let y = self.expr(no)?;
                let other = self.current.clone();
                self.jump(&end);
                self.label(&end);
                self.value(format!("phi {t} [ {x}, %{pred} ], [ {y}, %{other} ]"))
            }
            Sequence(before, tail) => {
                self.body(before)?;
                if self.ended { return Err("E_ARRAY_IR: terminal sequence".into()); }
                self.expr(tail)?
            }
            Call(i, args) => {
                self.calls.insert(*i);
                let mut call = format!("call {t} @f{i}({ENV}");
                for arg in args {
                    let v = self.expr(arg)?;
                    write!(call, ", {} {v}", ty(arg.ty)?).unwrap();
                }
                call.push(')');
                let v = if t == "void" { self.line(call); String::new() } else { self.value(call) };
                self.after_call();
                v
            }
            Alloc(n) => self.reserve(*n),
            FieldGet { obj, offset } => {
                let v = self.expr(obj)?;
                let p = self.field(&v, *offset);
                self.value(format!("load {t}, ptr {p}, align 1"))
            }
            ArrayStorage { from, cells, grow, .. } => {
                let array = self.value(format!("load i64, ptr %l{from}"));
                let count = self.expr(cells)?;
                let max = self.value("lshr i64 %limit, 3");
                let fits = self.value(format!("icmp ule i64 {count}, {max}"));
                self.guard(&fits, 3);
                let v = self.value(format!("call i64 @storage({ENV}, i64 {array}, i64 {count}, i1 {grow})"));
                self.after_call();
                v
            }
            ArrayCell { array, index, store } => {
                let a = self.value(format!("load i64, ptr %l{array}"));
                let i = self.value(format!("load i64, ptr %l{index}"));
                let header = self.field(&a, 0);
                let len = self.value(format!("load i64, ptr {header}"));
                let ok = self.value(format!("icmp ult i64 {i}, {len}"));
                self.guard(&ok, 10);
                let data_ptr = self.field(&a, 16);
                let data = self.value(format!("load i64, ptr {data_ptr}"));
                let bytes = self.value(format!("shl i64 {i}, 3"));
                let offset = self.value(format!("add i64 {data}, {bytes}"));
                let p = self.value(format!("getelementptr i8, ptr %heap, i64 {offset}"));
                if let Some(arg) = store {
                    let v = self.expr(arg)?;
                    self.line(format!("store {} {v}, ptr {p}, align 1", ty(arg.ty)?));
                    String::new()
                } else { self.value(format!("load {t}, ptr {p}, align 1")) }
            }
            AdtNew { tag, payload, .. } if e.ty == Type::OptionInt => {
                let result = self.reserve(16);
                let head = self.field(&result, 0);
                self.line(format!("store i32 {tag}, ptr {head}"));
                if let Some(arg) = payload {
                    let v = self.expr(arg)?;
                    let p = self.field(&result, 8);
                    self.line(format!("store i64 {v}, ptr {p}"));
                }
                result
            }
            AdtIs { obj, tag } if obj.ty == Type::OptionInt => {
                let v = self.expr(obj)?;
                let head = self.field(&v, 0);
                let actual = self.value(format!("load i32, ptr {head}"));
                self.value(format!("icmp eq i32 {actual}, {tag}"))
            }
            AdtPayload(obj) if obj.ty == Type::OptionInt => {
                let v = self.expr(obj)?;
                let payload = self.field(&v, 8);
                self.value(format!("load i64, ptr {payload}"))
            }
            _ => return Err(format!("E_ARRAY_IR: unsupported expression {:?}", std::mem::discriminant(&e.e))),
        })
    }
    fn body(&mut self, stmts: &[TStmt]) -> R<()> {
        for s in stmts {
            if self.ended { break; }
            match s {
                TStmt::Set(i, arg) => {
                    let v = self.expr(arg)?;
                    self.line(format!("store {} {v}, ptr %l{i}", ty(arg.ty)?));
                }
                TStmt::FieldSet { obj, offset, value, .. } => {
                    let base = self.expr(obj)?;
                    let p = self.field(&base, *offset);
                    let v = self.expr(value)?;
                    self.line(format!("store {} {v}, ptr {p}, align 1", ty(value.ty)?));
                }
                TStmt::Expr(e) => { self.expr(e)?; }
                TStmt::Return(arg) => {
                    if let Some(arg) = arg {
                        let v = self.expr(arg)?;
                        self.line(format!("ret {} {v}", ty(arg.ty)?));
                    } else { self.line("ret void"); }
                    self.ended = true;
                }
                TStmt::If(arms, other) => {
                    let end = self.id();
                    for (test, body) in arms {
                        let (yes, no) = (self.id(), self.id());
                        let cond = self.expr(test)?;
                        self.split(&cond, &yes, &no);
                        self.label(&yes);
                        self.body(body)?;
                        self.jump(&end);
                        self.label(&no);
                    }
                    if let Some(body) = other { self.body(body)?; }
                    self.jump(&end);
                    self.label(&end);
                }
                TStmt::Loop { cond, body, update } => {
                    let (test, start, step, end) = (self.id(), self.id(), self.id(), self.id());
                    self.jump(&test);
                    self.label(&test);
                    if let Some(c) = cond {
                        let v = self.expr(c)?;
                        self.split(&v, &start, &end);
                    } else { self.jump(&start); }
                    self.label(&start);
                    self.loops.push((step.clone(), end.clone()));
                    self.body(body)?;
                    self.loops.pop();
                    self.jump(&step);
                    self.label(&step);
                    self.body(update)?;
                    self.jump(&test);
                    self.label(&end);
                }
                TStmt::Block(body) => self.body(body)?,
                TStmt::Continue | TStmt::Break => {
                    let (step, end) = self.loops.last().ok_or("E_ARRAY_IR: loop control")?.clone();
                    self.jump(if matches!(s,TStmt::Break) { &end } else { &step });
                }
                TStmt::Panic(code) => {
                    self.line(format!("store i32 {code}, ptr %status"));
                    self.jump("fault");
                }
                TStmt::Unreachable => {
                    self.line("store i32 11, ptr %status");
                    self.jump("fault");
                }
                _ => return Err(format!("E_ARRAY_IR: unsupported statement {:?}", std::mem::discriminant(s))),
            }
            if self.ir.len() > LIMIT { return Err("E_SOURCE_LIMIT: native IR size".into()); }
        }
        Ok(())
    }

    fn emit(index: u32, f: &TFunc) -> R<Self> {
        let mut out = Self::default();
        let ret = ty(f.ret)?;
        let mut sig = format!("define internal {ret} @f{index}({ENV}");
        for (i, t) in f.params.iter().enumerate() {
            write!(sig, ", {} %a{i}", ty(*t)?).unwrap();
        }
        writeln!(out.ir, "{sig}) {{").unwrap();
        out.label("entry");
        if f.params.len()+f.locals.len() > 1024 { return Err("E_ARRAY_IR: frame too large".into()); }
        for (i, t) in f.params.iter().chain(&f.locals).enumerate() {
            let name = ty(*t)?;
            if name == "void" { return Err("E_ARRAY_IR: invalid local".into()); }
            out.line(format!("%l{i} = alloca {name}"));
            let initial = if i < f.params.len() { format!("%a{i}") } else { "zeroinitializer".into() };
            out.line(format!("store {name} {initial}, ptr %l{i}"));
        }
        out.body(&f.body)?;
        if !out.ended {
            if ret == "void" { out.line("ret void"); }
            else { out.line("store i32 11, ptr %status"); out.jump("fault"); }
        }
        out.label("fault");
        if ret == "void" { out.line("ret void"); }
        else { out.line(format!("ret {ret} zeroinitializer")); }
        out.ir.push_str("}\n");
        Ok(out)
    }
}

// Reject recursive calls and excessive depth even on a previously visited
// suffix of the graph. Emit only functions transitively reachable from main.
fn visit(p: &TProgram, i: u32, depth: usize, seen: &mut BTreeMap<u32, usize>, out: &mut String) -> R<usize> {
    if depth >= 64 { return Err("E_ARRAY_IR: maximum call depth".into()); }
    if let Some(&n) = seen.get(&i) {
        if n == 0 || n+depth > 64 { return Err("E_ARRAY_IR: recursive or deep call".into()); }
        return Ok(n);
    }
    seen.insert(i,0);
    let f = Function::emit(i, p.funcs.get(i as usize).ok_or("E_ARRAY_IR: invalid call")?)?;
    if out.len()+f.ir.len() > LIMIT { return Err("E_SOURCE_LIMIT: native IR size".into()); }
    out.push_str(&f.ir);
    let mut length = 1;
    for j in f.calls { length = length.max(1+visit(p, j, depth+1, seen, out)?); }
    seen.insert(i, length);
    Ok(length)
}

fn compile(source: &str) -> R<String> {
    let p = atto_compiler::check_hosted_ir(source).map_err(|e| e.to_string())?;
    let entry = p.funcs.get(p.main as usize).ok_or("E_ARRAY_IR: missing entry")?;
    if !entry.params.is_empty() || entry.ret != Type::Int || !p.data.is_empty() || !p.heap {
        return Err("E_ARRAY_IR: expected closed hosted numeric array program with main(): int".into());
    }
    let mut out = include_str!("arena.ll").replace("fENTRY", &format!("f{}", p.main));
    visit(&p,p.main,0,&mut BTreeMap::new(),&mut out)?;
    Ok(out)
}

fn run() -> R<()> {
    let args: Vec<_> = std::env::args_os().collect();
    if args.len()!=4 || args[2]!="-o" || !Path::new(&args[1]).extension().is_some_and(|x|x=="atto")
        || !Path::new(&args[3]).extension().is_some_and(|x|x=="ll") {
        return Err("usage: atto-llvm-array input.atto -o output.ll".into());
    }
    let mut source = String::new();
    std::fs::File::open(&args[1]).map_err(|e| e.to_string())?
        .take(atto_compiler::SOURCE_CAP as u64 + 1)
        .read_to_string(&mut source).map_err(|e| e.to_string())?;
    let ir = compile(&source)?;
    let mut file = std::fs::OpenOptions::new().write(true).create_new(true)
        .open(&args[3]).map_err(|e| e.to_string())?;
    if let Err(e) = file.write_all(ir.as_bytes()).and_then(|_|file.sync_all()) {
        drop(file);
        let _ = std::fs::remove_file(&args[3]);
        return Err(e.to_string());
    }
    Ok(())
}
fn main() {
    if let Err(message) = run() { eprintln!("{message}"); std::process::exit(1); }
}
