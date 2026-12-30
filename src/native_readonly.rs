//! Closed native readonly object profile. The candidate frontend is not
//! sufficient authority: every typed function and initializer is checked
//! below before any artifact is returned. No heap, raw-pointer syntax, FFI,
//! actors, escaping objects, or recursive calls. Constructors can only write
//! their own integer fields from integer parameters and checked arithmetic.
use std::fmt::Write;
use atto_compiler::ast::{Program, Type, BinOp, FieldMode};
use atto_compiler::check::{TProgram, TFunc, TExpr, TStmt, TE};

fn deny(why: &str) -> String { format!("E_NATIVE_READONLY: {why}") }

pub fn admit_source(p: &Program) -> Result<(), String> {
    if p.classes.is_empty() || p.classes.len() > 32 || p.funcs.len() > 64
        || !p.actors.is_empty() || p.actor_interface.is_some() || !p.enums.is_empty()
        || p.funcs.iter().any(|f| f.is_generator || f.ret != Type::Int
            || f.params.iter().any(|a| a.mutable || a.omittable))
        || p.classes.iter().any(|c| c.ctor.as_ref().is_some_and(|k| k.params.len() > 8
            || k.params.iter().any(|p| p.ty != Type::Int || p.mutable || p.exclusive || p.omittable))
            || !c.methods.is_empty()
            || c.fields.is_empty() || c.fields.len() > 32
            || c.fields.iter().any(|f| f.ty != Type::Int)) {
        return Err(deny("only closed integer-field classes and synchronous int functions"));
    }
    Ok(())
}

fn llty(t: Type) -> Result<&'static str, String> {
    match t { Type::Int => Ok("i64"), Type::Class(_) => Ok("ptr"), _ => Err(deny("unsupported signature")) }
}

struct Emit<'a> {
    p: &'a TProgram,
    widths: &'a [usize],
    f: &'a TFunc,
    index: usize,
    values: Vec<Option<String>>,
    out: String,
    next: usize,
    function_count: usize,
    ranks: &'a [usize],
    rank: usize,
}
impl Emit<'_> {
    fn temp(&mut self, instruction: String) -> String {
        let name = format!("%v{}", self.next);
        self.next += 1;
        writeln!(self.out, "  {name} = {instruction}").unwrap();
        name
    }
    fn local(&self, v: &TE) -> Result<String, String> {
        let TExpr::Local(slot) = &v.e else { return Err(deny("named local required")); };
        let slot = *slot as usize;
        let t = if slot < self.f.params.len() { self.f.params.get(slot) }
            else { self.f.locals.get(slot-self.f.params.len()) };
        if t != Some(&v.ty) { return Err(deny("local type mismatch")); }
        self.values.get(slot).and_then(Clone::clone).ok_or_else(|| deny("uninitialized local"))
    }
    fn expr(&mut self, v: &TE, depth: usize) -> Result<String, String> {
        if depth > 32 || v.ty != Type::Int { return Err(deny("integer expression budget/type")); }
        match &v.e {
            TExpr::I64(n) => Ok(n.to_string()),
            TExpr::Local(_) => self.local(v),
            TExpr::FieldGet { obj, offset } => {
                let Type::Class(c) = obj.ty else { return Err(deny("field receiver")); };
                let width = *self.widths.get(c as usize).ok_or_else(|| deny("unknown layout"))?;
                if *offset % 8 != 0 || (*offset as usize)/8 >= width { return Err(deny("field offset")); }
                let pointer = self.local(obj)?;
                let field = self.temp(format!("getelementptr i8, ptr {pointer}, i64 {offset}"));
                Ok(self.temp(format!("load i64, ptr {field}, align 8")))
            }
            TExpr::Bin(op, a, b) => {
                let helper = match op {
                    BinOp::Add => "add", BinOp::Sub => "sub", BinOp::Mul => "mul",
                    _ => return Err(deny("only checked add/sub/mul")),
                };
                let left = self.expr(a, depth+1)?;
                let right = self.expr(b, depth+1)?;
                Ok(self.temp(format!("call i64 @atto_ro_{helper}(i64 {left}, i64 {right})")))
            }
            TExpr::Call(target, args) => {
                let target = *target as usize;
                // A strict declaration-order DAG is this profile's bounded
                // call-depth certificate. No recursive or forward edges.
                if target >= self.index || target >= self.function_count
                    || target == self.p.main as usize { return Err(deny("call graph not a closed DAG")); }
                let callee = &self.p.funcs[target];
                if callee.ret != Type::Int || args.len() != callee.params.len() {
                    return Err(deny("call signature"));
                }
                let mut pieces = Vec::new();
                for (arg, expected) in args.iter().zip(&callee.params) {
                    if arg.ty != *expected { return Err(deny("argument nominal type")); }
                    let value = if matches!(*expected, Type::Class(_)) {
                        self.local(arg)?
                    } else { self.expr(arg, depth+1)? };
                    pieces.push(format!("{} {value}", llty(*expected)?));
                }
                let callee_rank = *self.ranks.get(target).ok_or_else(|| deny("missing direct call rank"))?;
                self.rank = self.rank.max(callee_rank.checked_add(1).ok_or_else(|| deny("call rank overflow"))?);
                Ok(self.temp(format!("call i64 @atto_ro_f{target}({})", pieces.join(", "))))
            }
            _ => Err(deny("unsupported or effectful expression")),
        }
    }
}

// Verify compiler-generated constructor shape and read its checked integer
// initialization values. Never execute the Wasm bump-heap factory as a
// native pointer producer.
fn factory(f: &TFunc, class: usize, width: usize, required: u32, ctor: Option<(usize, &TFunc)>) -> Result<Vec<(usize, Init)>, String> {
    let ty = Type::Class(class as u32);
    let receiver = f.params.len() as u32;
    let defaults = width - required.count_ones() as usize;
    if (ctor.is_none() && receiver != 0) || f.params.iter().any(|t| *t != Type::Int) || f.ret != ty || f.locals != [ty]
        || f.body.len() != defaults+2+usize::from(ctor.is_some()) { return Err(deny("factory signature")); }
    if !matches!(&f.body[0], TStmt::Set(slot, TE { e: TExpr::Alloc(n), ty: t })
        if *slot == receiver && *t == ty && *n as usize == width*8) { return Err(deny("factory allocation")); }
    let mut values = Vec::new();
    for (index, stmt) in (0..width).filter(|i| required & (1 << i) == 0).zip(&f.body[1..1+defaults]) {
        let TStmt::FieldSet { obj, offset, ty: field_ty, value } = stmt else {
            return Err(deny("factory initialization"));
        };
        if obj.ty != ty || !matches!(&obj.e, TExpr::Local(slot) if *slot == receiver)
            || *offset as usize != index*8 || *field_ty != Type::Int || value.ty != Type::Int {
            return Err(deny("factory layout"));
        }
        // Declaration initializers have no access to constructor parameters or self.
        values.push((index, Init::check(value, 0, None, 0)?));
    }
    if !matches!(f.body.last(), Some(TStmt::Return(Some(TE { e: TExpr::Local(slot), ty: t }))) if *slot == receiver && *t == ty) {
        return Err(deny("factory result"));
    }
    if let Some((index, body)) = ctor {
        let TStmt::Expr(TE { e: TExpr::Call(target, args), ty: Type::Void }) = &f.body[defaults+1]
            else { return Err(deny("missing constructor call")); };
        if *target as usize != index || body.ret != Type::Void || !body.locals.is_empty()
            || body.params.first() != Some(&ty) || body.params[1..] != f.params
            || args.len() != body.params.len() {
            return Err(deny("constructor ABI"));
        }
        for (i, arg) in args.iter().enumerate() {
            let expected = if i == 0 { receiver } else { (i-1) as u32 };
            if arg.ty != body.params[i] || !matches!(arg.e, TExpr::Local(slot) if slot == expected) {
                return Err(deny("constructor argument provenance"));
            }
        }
    }
    Ok(values)
}


// Validate all constructor bodies, including unreachable ones. The plan holds
// no receiver reference and cannot publish self or call another function.
enum Init {
    Literal(i64),
    Argument(usize),
    Field(u32),
    Checked(&'static str, Box<Init>, Box<Init>),
}

impl Init {
    fn check(value: &TE, arity: usize, receiver: Option<(Type, u32)>, depth: usize) -> Result<Self, String> {
        if depth > 32 || value.ty != Type::Int { return Err(deny("constructor expression")); }
        match &value.e {
            TExpr::I64(n) => Ok(Self::Literal(*n)),
            TExpr::Local(i) if *i > 0 && (*i as usize) <= arity => Ok(Self::Argument(*i as usize - 1)),
            TExpr::FieldGet { obj, offset } => {
                let (class, readable) = receiver.ok_or_else(|| deny("field read outside constructor"))?;
                let bit = 1u32.checked_shl(offset / 8).ok_or_else(|| deny("constructor read offset"))?;
                if obj.ty != class || !matches!(obj.e, TExpr::Local(0)) || offset % 8 != 0 {
                    return Err(deny("invalid constructor field receiver or offset"));
                }
                if readable & bit == 0 {
                    return Err(deny("field read before definite initialization"));
                }
                Ok(Self::Field(*offset))
            }
            TExpr::Bin(op, a, b) => {
                let helper = match op {
                    BinOp::Add => "add", BinOp::Sub => "sub", BinOp::Mul => "mul",
                    _ => return Err(deny("unsupported constructor arithmetic")),
                };
                Ok(Self::Checked(helper, Box::new(Self::check(a, arity, receiver, depth+1)?),
                    Box::new(Self::check(b, arity, receiver, depth+1)?)))
            }
            _ => Err(deny("constructor requires integer literals or parameters")),
        }
    }

    fn emit(&self, e: &mut Emit<'_>, args: &[String], ptr: &str) -> String {
        match self {
            Self::Literal(n) => n.to_string(),
            Self::Argument(i) => args[*i].clone(),
            Self::Field(offset) => {
                let field = e.temp(format!("getelementptr i8, ptr {ptr}, i64 {offset}"));
                e.temp(format!("load i64, ptr {field}, align 8"))
            }
            Self::Checked(helper, a, b) => {
                let left = a.emit(e, args, ptr);
                let right = b.emit(e, args, ptr);
                e.temp(format!("call i64 @atto_ro_{helper}(i64 {left}, i64 {right})"))
            }
        }
    }
}

// Bits in must are written on every path. Bits in may block a second write
// even when only one predecessor wrote the field.
#[derive(Clone, Copy, Default)]
struct Assigned { must: u32, may: u32 }

enum Step {
    Write(u32, Init),
    Branch(Vec<Arm>, Vec<Step>),
}
struct Arm { pred: &'static str, lhs: Init, rhs: Init, steps: Vec<Step> }

struct Proof {
    class: Type,
    writable: u32,
    defaults: u32,
    arity: usize,
    budget: usize,
}

impl Proof {
    fn block(&mut self, stmts: &[TStmt], state: &mut Assigned, depth: usize) -> Result<Vec<Step>, String> {
        if depth > 16 { return Err(deny("constructor nesting limit")); }
        let mut steps = Vec::new();
        for stmt in stmts {
            self.budget = self.budget.checked_sub(1).ok_or_else(|| deny("constructor statement limit"))?;
            // RHS and guards see only stores that precede this statement on every path.
            let receiver = Some((self.class, self.defaults | state.must));
            match stmt {
                TStmt::FieldSet { obj, offset, ty: Type::Int, value } => {
                    let bit = 1u32.checked_shl(offset / 8).ok_or_else(|| deny("constructor field offset"))?;
                    if obj.ty != self.class || !matches!(obj.e, TExpr::Local(0))
                        || offset % 8 != 0 || self.writable & bit == 0 || state.may & bit != 0 {
                        return Err(deny("invalid or repeated constructor field assignment"));
                    }
                    steps.push(Step::Write(*offset, Init::check(value, self.arity, receiver, 0)?));
                    state.must |= bit;
                    state.may |= bit;
                }
                TStmt::If(arms, other) if !arms.is_empty() && arms.len() <= 16 => {
                    let mut branches = Vec::new();
                    let mut joined = *state;
                    // An absent else preserves the incoming state.
                    let fallback = self.block(other.as_deref().unwrap_or_default(), &mut joined, depth+1)?;
                    for (cond, body) in arms {
                        let TE { ty: Type::Bool, e: TExpr::Bin(op, lhs, rhs) } = cond
                            else { return Err(deny("constructor requires integer comparison")); };
                        let pred = match op {
                            BinOp::Eq => "eq", BinOp::Ne => "ne", BinOp::Lt => "slt",
                            BinOp::Le => "sle", BinOp::Gt => "sgt", BinOp::Ge => "sge",
                            _ => return Err(deny("invalid constructor comparison")),
                        };
                        let mut path = *state;
                        branches.push(Arm { pred, lhs: Init::check(lhs, self.arity, receiver, 0)?,
                            rhs: Init::check(rhs, self.arity, receiver, 0)?, steps: self.block(body, &mut path, depth+1)? });
                        joined.must &= path.must;
                        joined.may |= path.may;
                    }
                    *state = joined;
                    steps.push(Step::Branch(branches, fallback));
                }
                _ => return Err(deny("unsupported constructor statement")),
            }
        }
        Ok(steps)
    }
}

fn emit_steps(e: &mut Emit<'_>, steps: &[Step], inputs: &[String], ptr: &str) {
    for step in steps {
        match step {
            Step::Write(offset, expr) => {
                let value = expr.emit(e, inputs, ptr);
                let field = e.temp(format!("getelementptr i8, ptr {ptr}, i64 {offset}"));
                writeln!(e.out, "  store i64 {value}, ptr {field}, align 8").unwrap();
            }
            Step::Branch(arms, fallback) => {
                let id = e.next;
                e.next += 1;
                for (i, arm) in arms.iter().enumerate() {
                    let lhs = arm.lhs.emit(e, inputs, ptr);
                    let rhs = arm.rhs.emit(e, inputs, ptr);
                    let test = e.temp(format!("icmp {} i64 {lhs}, {rhs}", arm.pred));
                    writeln!(e.out, "  br i1 {test}, label %yes{id}_{i}, label %no{id}_{i}\nyes{id}_{i}:").unwrap();
                    emit_steps(e, &arm.steps, inputs, ptr);
                    writeln!(e.out, "  br label %join{id}\nno{id}_{i}:").unwrap();
                }
                emit_steps(e, fallback, inputs, ptr);
                writeln!(e.out, "  br label %join{id}\njoin{id}:").unwrap();
            }
        }
    }
}

struct Plan {
    factory: usize,
    arity: usize,
    initial: Vec<(usize, Init)>,
    writes: Vec<Step>,
}

pub fn emit(source: &Program, p: &TProgram) -> Result<String, String> {
    admit_source(source)?;
    if !p.actors.is_empty() || !p.globals.is_empty() || !p.generators.is_empty()
        || !p.imports.is_empty() || p.strings || p.guest_eh || !p.data.is_empty()
        || !p.heap || p.funcs.len() != source.funcs.len()+source.classes.len()
            + source.classes.iter().filter(|c| c.ctor.is_some()).count() {
        return Err(deny("unexpected runtime capability"));
    }
    let count = source.funcs.len();
    let widths: Vec<_> = source.classes.iter().map(|c| c.fields.len()).collect();
    let mut initializers = Vec::new();
    let mut cursor = count;
    for (class, &width) in widths.iter().enumerate() {
        let decl = &source.classes[class];
        let f = &p.funcs[cursor];
        let ctor = decl.ctor.as_ref().map(|_| (cursor+1, &p.funcs[cursor+1]));
        if f.params.len() != decl.ctor.as_ref().map_or(0, |k| k.params.len()) {
            return Err(deny("source constructor arity"));
        }
        let mut required = 0u32;
        let mut writable = 0u32;
        for (i, field) in decl.fields.iter().enumerate() {
            match field.mode {
                FieldMode::DeferredFinal => required |= 1 << i,
                FieldMode::Constructor => writable |= 1 << i,
                _ => {}
            }
        }
        let initial = factory(f, class, width, required, ctor)?;
        let defaults = initial.iter().fold(0u32, |bits, (i, _)| bits | (1u32 << i));
        let mut state = Assigned::default();
        let writes = if let Some((_, body)) = ctor {
            Proof { class: Type::Class(class as u32), defaults, writable: writable | required,
                arity: f.params.len(), budget: 256 }.block(&body.body, &mut state, 0)?
        } else { Vec::new() };
        if state.must & required != required {
            return Err(deny("final field not initialized on every constructor path"));
        }
        initializers.push(Plan { factory: cursor, arity: f.params.len(), initial, writes });
        cursor += 1 + usize::from(ctor.is_some());
    }
    let main = p.main as usize;
    if main >= count { return Err(deny("main index")); }
    let mut out = String::from("; Closed native readonly stack-object profile\ndeclare void @llvm.trap()\n");
    for (name, intrinsic) in [("add","sadd"),("sub","ssub"),("mul","smul")] {
        writeln!(out, "declare {{ i64, i1 }} @llvm.{intrinsic}.with.overflow.i64(i64, i64)\ndefine internal i64 @atto_ro_{name}(i64 %a, i64 %b) {{\nentry:\n  %r = call {{ i64, i1 }} @llvm.{intrinsic}.with.overflow.i64(i64 %a, i64 %b)\n  %bad = extractvalue {{ i64, i1 }} %r, 1\n  br i1 %bad, label %trap, label %ok\ntrap:\n  call void @llvm.trap()\n  unreachable\nok:\n  %v = extractvalue {{ i64, i1 }} %r, 0\n  ret i64 %v\n}}").unwrap();
    }
    // Resource receipt is accumulated only while lowering admitted typed nodes.
    // Stack payload excludes native spills, alignment padding, ABI and helper frames.
    let mut ranks = Vec::with_capacity(count);
    let mut root_objects = 0usize;
    let mut root_payload_bytes = 0usize;
    for (index, f) in p.funcs[..count].iter().enumerate() {
        if f.ret != Type::Int || f.params.len() > 8 || f.locals.len() > 16
            || (index != main && f.locals.iter().any(|t| *t != Type::Int))
            || (index == main && (!f.params.is_empty()
                || f.locals.iter().any(|t| !matches!(t, Type::Class(_) | Type::Int)))) {
            return Err(deny("function frame"));
        }
        let params = f.params.iter().enumerate().map(|(i,t)|
            Ok(format!("{} %arg{i}", llty(*t)?))).collect::<Result<Vec<_>,String>>()?;
        let mut e = Emit { p, widths: &widths, f, index,
            values: (0..f.params.len()).map(|i| Some(format!("%arg{i}"))).collect(),
            out: format!("define internal i64 @atto_ro_f{index}({}) {{\nentry:\n", params.join(", ")),
            next: 0, function_count: count, ranks: &ranks, rank: 1 };
        e.values.resize(f.params.len()+f.locals.len(), None);
        let (last, prefix) = f.body.split_last().ok_or_else(|| deny("empty body"))?;
        for stmt in prefix {
            // A scalar local is single-definition SSA. Do not turn a formal
            // write or a second definition into a silent rebinding. Initializer
            // runs in source order, with all existing expression/loan gates.
            if let TStmt::Set(slot, value) = stmt {
                if value.ty == Type::Int {
                    let slot = *slot as usize;
                    let local = slot.checked_sub(f.params.len())
                        .ok_or_else(|| deny("formal reassignment"))?;
                    if f.locals.get(local) != Some(&Type::Int)
                        || e.values.get(slot).and_then(|v| v.as_ref()).is_some() {
                        return Err(deny("scalar SSA definition"));
                    }
                    let scalar = e.expr(value, 0)?;
                    e.values[slot] = Some(scalar);
                    continue;
                }
            }
            if index != main { return Err(deny("helper may only define scalar SSA locals")); }
            let TStmt::Set(slot, TE { e: TExpr::Call(target,args), ty: Type::Class(class) }) = stmt
                else { return Err(deny("only root-local allocation bindings")); };
            let slot = *slot as usize;
            let class = *class as usize;
            if f.locals.get(slot) != Some(&Type::Class(class as u32))
                || e.values.get(slot).and_then(|v| v.as_ref()).is_some()
            {
                return Err(deny("root binding provenance"));
            }
            let plan = initializers.get(class).ok_or_else(|| deny("class layout"))?;
            if *target as usize != plan.factory || args.len() != plan.arity {
                return Err(deny("constructor identity"));
            }
            // Evaluate every input once in source order, even unused arguments.
            let inputs = args.iter().map(|arg| e.expr(arg, 0)).collect::<Result<Vec<_>, _>>()?;
            let width = widths[class];
            root_objects = root_objects.checked_add(1).ok_or_else(|| deny("object count overflow"))?;
            let payload = width.checked_mul(8).ok_or_else(|| deny("object payload overflow"))?;
            root_payload_bytes = root_payload_bytes.checked_add(payload).ok_or_else(|| deny("root payload overflow"))?;
            let ptr = e.temp(format!("alloca [{} x i64], align 8", width));
            for (offset, expr) in &plan.initial {
                let value = expr.emit(&mut e, &[], &ptr);
                let field = e.temp(format!("getelementptr i8, ptr {ptr}, i64 {}", offset*8));
                writeln!(e.out, "  store i64 {value}, ptr {field}, align 8").unwrap();
            }
            emit_steps(&mut e, &plan.writes, &inputs, &ptr);
            // No caller can name the root until all checked writes succeed.
            e.values[slot] = Some(ptr);
        }
        let TStmt::Return(Some(value)) = last else { return Err(deny("scalar return required")); };
        let result = e.expr(value,0)?;
        writeln!(e.out, "  ret i64 {result}\n}}").unwrap();
        out.push_str(&e.out);
        let rank = e.rank;
        ranks.push(rank);
    }
    writeln!(out, "define i32 @main() {{\nentry:\n  %answer = call i64 @atto_ro_f{main}()\n  %code = trunc i64 %answer to i32\n  ret i32 %code\n}}").unwrap();
    // Informational IR receipt, not a standalone authorization token or a
    // certificate of optimized machine stack size. No heap operation is emitted
    // by this closed profile; the source-typed factory is replaced by root alloca.
    writeln!(out, "; ATTO_READONLY_RESOURCE_V1 root_objects={root_objects} root_payload_bytes={root_payload_bytes} guest_call_depth={} heap_ops=0", ranks[main]).unwrap();
    Ok(out)
}
