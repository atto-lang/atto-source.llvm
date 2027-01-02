//! LLVM IR for one event-sourced durable actor.
//!
//! The module exports one constant, `atto_event_sourced_program_v1`. Its layout is
//! `Program` in `src/main/cpp/oreslang/runtime/EventSourcedActorV1.hpp`.
//!
//! A value is a row of cells, `{ i64, ptr }`. Cell 0 holds the enum case, counted
//! from 1, or 1 for anything else. The fields follow in stored order. An int or bool
//! is in the i64. A string is its length and its bytes. Strings point into the inputs
//! or into constants, so the functions do not allocate.

use crate::sha256;
use atto_compiler::event_sourced::{Actor, Arm, Case, Expr, Op, Scalar, Shape, Stmt, TypeId};

/// Names this compiler in the replay rules. Change it if the same source would ever
/// compute a different state, so that owners replay and do not trust a stored state.
const REPLAY_VERSION: &str = "atto-source.llvm-replay-v1";

pub fn compile(source: &str) -> Result<String, String> {
    Ok(emit(&atto_compiler::event_sourced::compile(source)?))
}

/// Adds the event-sourced actors of a program to its own module, with the table that
/// `NativeSourceRootV1.cpp` reads. `sources` are the files that define them.
pub fn add_to_program(ir: &mut String, sources: &[String]) -> Result<(), String> {
    let mut table = Vec::new();
    let mut names = std::collections::BTreeSet::new();
    for (number, source) in sources.iter().enumerate() {
        let actor = atto_compiler::event_sourced::compile(source)?;
        let name = format!("{}.{}", actor.namespace, actor.stored_type());
        if !names.insert(name.clone()) {
            return Err(format!("E_EVENT_SOURCED_CALL: two files define the actor {name}, and both would use the same stored events"));
        }
        // All names of the actor start with '@', and its texts are written in hex.
        let own = format!("@atto_actor{number}.");
        for line in emit(&actor).lines() {
            let once = line.starts_with("declare ") || line.starts_with("%cell = ");
            let known = |found: &str| match line.strip_prefix("declare ") {
                Some(rest) => {
                    let name = &rest[rest.find('@').unwrap_or(0)..=rest.find('(').unwrap_or(0)];
                    found.starts_with("declare ") && found.contains(name)
                }
                None => found == line,
            };
            if once && ir.lines().any(known) {
                continue;
            }
            let line = if once { line.to_owned() } else { line.replace('@', &own).replace(&format!("{own}llvm."), "@llvm.").replace(&format!("{own}memcmp("), "@memcmp(") };
            ir.push_str(&line);
            ir.push('\n');
        }
        table.push(format!("ptr {own}atto_event_sourced_program_v1"));
    }
    ir.push_str(&format!(
        "\n@atto_event_sourced_program_count_v1 = constant i64 {0}\n@atto_event_sourced_programs_v1 = constant [{0} x ptr] [{1}]\n",
        table.len(),
        table.join(", ")
    ));
    Ok(())
}

fn emit(actor: &Actor) -> String {
    let rules = sha256::sha256(format!("{REPLAY_VERSION}\n{}", actor.replay_text()).as_bytes());
    let mut constants = Vec::new();
    let mut functions = String::new();
    const LIST: &str = "ptr %in0, ptr %in1, ptr %out, ptr %count";
    let mut methods = vec![
        ("initial", "ptr %out", None, actor.state),
        ("decide", LIST, Some((&actor.decide, actor.command)), actor.event),
        ("apply_event", "ptr %in0, ptr %in1, ptr %out", Some((&actor.apply_event, actor.event)), actor.state),
    ];
    if let Some((effect, body)) = &actor.effects {
        methods.push(("effects", LIST, Some((body, actor.event)), *effect));
    }
    for (name, parameters, body, result) in methods {
        let mut lowering = Lowering {
            actor, result, constants: &mut constants, out: String::new(), next: 0, block: "entry".into(), locals: Vec::new(),
        };
        match body {
            None => {
                let value = lowering.value(&actor.initial);
                lowering.store(&value, "%out", 0);
                lowering.line("ret i32 0");
            }
            Some((body, second)) => {
                lowering.locals = vec![Some(Value::At(actor.state, "%in0".into())), Some(Value::At(second, "%in1".into()))];
                lowering.body(body);
            }
        }
        functions.push_str(&format!(
            "define internal i32 @{name}({parameters}) {{\nentry:\n{}overflow:\n  ret i32 1\nunknown_case:\n  ret i32 2\n}}\n\n",
            lowering.out
        ));
    }
    let mut globals = String::new();
    let mut texts = vec![
        ("namespace", actor.namespace.clone()),
        ("actor_type", actor.stored_type()),
        ("state_type", actor.types[actor.state].text()),
        ("command_type", actor.types[actor.command].text()),
        ("event_type", actor.types[actor.event].text()),
    ];
    let (mut effect_type, mut effects) = ("null", "null");
    if let Some((effect, _)) = &actor.effects {
        texts.push(("effect_type", actor.types[*effect].text()));
        (effect_type, effects) = ("@effect_type", "@effects");
    }
    for (name, bytes) in texts {
        globals.push_str(&constant(name, format!("{bytes}\0").as_bytes()));
    }
    globals.push_str(&constant("replay_rules", &rules));
    for (i, text) in constants.iter().enumerate() {
        globals.push_str(&constant(&format!("text{i}"), text.as_bytes()));
    }
    format!(
        "; Event-sourced durable actor {}\n%cell = type {{ i64, ptr }}\n\n{globals}\n\
         @atto_event_sourced_program_v1 = constant {{ i64, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr }} {{\n  \
         i64 2, ptr @namespace, ptr @actor_type, ptr @state_type, ptr @command_type, ptr @event_type, ptr {effect_type},\n  \
         ptr @replay_rules, ptr @initial, ptr @decide, ptr @apply_event, ptr {effects}\n}}\n\n{functions}\
         declare {{ i64, i1 }} @llvm.sadd.with.overflow.i64(i64, i64)\n\
         declare {{ i64, i1 }} @llvm.ssub.with.overflow.i64(i64, i64)\n\
         declare {{ i64, i1 }} @llvm.smul.with.overflow.i64(i64, i64)\n\
         declare i32 @memcmp(ptr, ptr, i64)\n",
        actor.name
    )
}

fn constant(name: &str, bytes: &[u8]) -> String {
    let text: String = bytes.iter().map(|b| format!("\\{b:02X}")).collect();
    format!("@{name} = private unnamed_addr constant [{} x i8] c\"{text}\"\n", bytes.len())
}

#[derive(Clone)]
enum Value {
    Int(String),
    Bool(String),
    /// Pointer and length.
    Text(String, String),
    /// A record or enum built here: its case and fields.
    Made(usize, Vec<Value>),
    /// A value in cells.
    At(TypeId, String),
}

struct Lowering<'a> {
    actor: &'a Actor,
    /// The type that the function returns, or of each value in its list.
    result: TypeId,
    constants: &'a mut Vec<String>,
    out: String,
    next: usize,
    block: String,
    locals: Vec<Option<Value>>,
}

impl Lowering<'_> {
    fn line(&mut self, text: impl AsRef<str>) {
        self.out.push_str("  ");
        self.out.push_str(text.as_ref());
        self.out.push('\n');
    }
    /// Emits an instruction and returns the name of its result.
    fn temp(&mut self, text: impl AsRef<str>) -> String {
        self.next += 1;
        let name = format!("%t{}", self.next);
        self.line(format!("{name} = {}", text.as_ref()));
        name
    }
    fn label(&mut self) -> String {
        self.next += 1;
        format!("b{}", self.next)
    }
    fn start(&mut self, label: String) {
        self.out.push_str(&format!("{label}:\n"));
        self.block = label;
    }
    fn branch(&mut self, condition: &str, yes: &str, no: &str) {
        self.line(format!("br i1 {condition}, label %{yes}, label %{no}"));
    }

    fn cell(&mut self, base: &str, index: usize, part: usize) -> String {
        self.temp(format!("getelementptr inbounds %cell, ptr {base}, i64 {index}, i32 {part}"))
    }
    fn load(&mut self, base: &str, index: usize, kind: Scalar) -> Value {
        let number = self.cell(base, index, 0);
        let number = self.temp(format!("load i64, ptr {number}"));
        match kind {
            Scalar::Int => Value::Int(number),
            Scalar::Bool => Value::Bool(self.temp(format!("icmp ne i64 {number}, 0"))),
            Scalar::Text => {
                let bytes = self.cell(base, index, 1);
                Value::Text(self.temp(format!("load ptr, ptr {bytes}")), number)
            }
        }
    }
    /// Writes a value to a row of cells that starts at `first`.
    fn store(&mut self, value: &Value, base: &str, first: usize) {
        let (case, fields) = match value {
            Value::Made(case, fields) => (format!("{}", case + 1), fields.clone()),
            Value::At(ty, from) => {
                // Cells of another case hold zero, so copying every cell is safe.
                let (from, count) = (from.clone(), width(self.actor, *ty));
                for i in 0..count {
                    let source = self.temp(format!("getelementptr inbounds %cell, ptr {from}, i64 {i}"));
                    let cell = self.temp(format!("load %cell, ptr {source}"));
                    let target = self.temp(format!("getelementptr inbounds %cell, ptr {base}, i64 {}", first + i));
                    self.line(format!("store %cell {cell}, ptr {target}"));
                }
                return;
            }
            scalar => ("1".into(), vec![scalar.clone()]),
        };
        let target = self.cell(base, first, 0);
        self.line(format!("store i64 {case}, ptr {target}"));
        for (i, field) in fields.iter().enumerate() {
            let number = match field {
                Value::Int(number) => number.clone(),
                Value::Bool(flag) => self.temp(format!("zext i1 {flag} to i64")),
                Value::Text(bytes, length) => {
                    let target = self.cell(base, first + 1 + i, 1);
                    self.line(format!("store ptr {bytes}, ptr {target}"));
                    length.clone()
                }
                Value::Made(..) | Value::At(..) => unreachable!("a field is a scalar"),
            };
            let target = self.cell(base, first + 1 + i, 0);
            self.line(format!("store i64 {number}, ptr {target}"));
        }
    }

    fn body(&mut self, body: &[Stmt]) {
        for stmt in body {
            match stmt {
                Stmt::Const(local, value) => {
                    let value = self.value(value);
                    self.set(*local, value);
                }
                Stmt::Return(value) => {
                    let value = self.value(value);
                    self.store(&value, "%out", 0);
                    self.line("ret i32 0");
                }
                Stmt::Refuse(reason) => {
                    let reason = self.value(reason);
                    self.store(&reason, "%out", 0);
                    self.line("ret i32 3");
                }
                Stmt::List(items) => {
                    let width = width(self.actor, self.result);
                    for (i, item) in items.iter().enumerate() {
                        let item = self.value(item);
                        self.store(&item, "%out", i * width);
                    }
                    self.line(format!("store i64 {}, ptr %count", items.len()));
                    self.line("ret i32 0");
                }
                Stmt::If(branches, otherwise) => {
                    let done = self.label();
                    for (condition, body) in branches {
                        let (yes, no) = (self.label(), self.label());
                        let condition = self.bool(condition);
                        self.branch(&condition, &yes, &no);
                        self.start(yes);
                        self.body_then(body, &done);
                        self.start(no);
                    }
                    self.body_then(otherwise, &done);
                    self.finish(stmt, done);
                }
                Stmt::Match(subject, ty, arms) => {
                    self.select(subject, *ty, arms, stmt);
                }
            }
        }
    }
    fn body_then(&mut self, body: &[Stmt], done: &str) {
        self.body(body);
        if !returns(body) {
            self.line(format!("br label %{done}"));
        }
    }
    /// Continues after a branch, unless every path in it returned.
    fn finish(&mut self, stmt: &Stmt, done: String) {
        if !returns(std::slice::from_ref(stmt)) {
            self.start(done);
        }
    }
    fn set(&mut self, local: usize, value: Value) {
        if self.locals.len() <= local {
            self.locals.resize(local + 1, None);
        }
        self.locals[local] = Some(value);
    }

    fn select(&mut self, subject: &Expr, ty: TypeId, arms: &[Arm], stmt: &Stmt) {
        let subject = self.value(subject);
        let case = match &subject {
            Value::At(_, base) => {
                let case = self.cell(&base.clone(), 0, 0);
                self.temp(format!("load i64, ptr {case}"))
            }
            Value::Made(case, _) => (case + 1).to_string(),
            _ => unreachable!("match is on an enum"),
        };
        let done = self.label();
        let labels: Vec<String> = arms.iter().map(|_| self.label()).collect();
        let other = arms.iter().position(|arm| arm.case.is_none()).map_or("unknown_case".into(), |i| labels[i].clone());
        let targets: String = arms.iter().zip(&labels)
            .filter_map(|(arm, label)| arm.case.map(|case| format!(" i64 {}, label %{label}", case + 1))).collect();
        self.line(format!("switch i64 {case}, label %{other} [{targets} ]"));
        for (arm, label) in arms.iter().zip(labels) {
            self.start(label);
            for &(field, local) in &arm.binds {
                let kind = self.actor.types[ty].cases()[arm.case.unwrap()].fields[field].1;
                let value = match &subject {
                    Value::At(_, base) => self.load(&base.clone(), 1 + field, kind),
                    Value::Made(made, fields) if Some(*made) == arm.case => fields[field].clone(),
                    // This arm never runs, because the value was built with another case.
                    _ => match kind {
                        Scalar::Int => Value::Int("0".into()),
                        Scalar::Bool => Value::Bool("false".into()),
                        Scalar::Text => Value::Text("null".into(), "0".into()),
                    },
                };
                self.set(local, value);
            }
            self.body_then(&arm.body, &done);
        }
        self.finish(stmt, done);
    }

    fn int(&mut self, expr: &Expr) -> String {
        match self.value(expr) {
            Value::Int(value) => value,
            _ => unreachable!("checked as int"),
        }
    }
    fn bool(&mut self, expr: &Expr) -> String {
        match self.value(expr) {
            Value::Bool(value) => value,
            _ => unreachable!("checked as bool"),
        }
    }
    fn checked(&mut self, name: &str, left: &str, right: &str) -> Value {
        let pair = self.temp(format!("call {{ i64, i1 }} @llvm.{name}.with.overflow.i64(i64 {left}, i64 {right})"));
        let value = self.temp(format!("extractvalue {{ i64, i1 }} {pair}, 0"));
        let overflow = self.temp(format!("extractvalue {{ i64, i1 }} {pair}, 1"));
        let next = self.label();
        self.branch(&overflow, "overflow", &next);
        self.start(next);
        Value::Int(value)
    }

    fn value(&mut self, expr: &Expr) -> Value {
        match expr {
            Expr::Int(number) => Value::Int(number.to_string()),
            Expr::Bool(flag) => Value::Bool(flag.to_string()),
            Expr::Text(text) => {
                let index = self.constants.iter().position(|other| other == text).unwrap_or_else(|| {
                    self.constants.push(text.clone());
                    self.constants.len() - 1
                });
                Value::Text(format!("@text{index}"), text.len().to_string())
            }
            Expr::Local(local) => match self.locals[*local].clone().unwrap() {
                Value::At(ty, base) if matches!(self.actor.types[ty].shape, Shape::Scalar(_)) => {
                    let Shape::Scalar(kind) = self.actor.types[ty].shape else { unreachable!() };
                    self.load(&base, 1, kind)
                }
                value => value,
            },
            Expr::Field(of, field) => match self.value(of) {
                Value::At(ty, base) => {
                    let kind = self.actor.types[ty].cases()[0].fields[*field].1;
                    self.load(&base, 1 + field, kind)
                }
                Value::Made(_, fields) => fields[*field].clone(),
                _ => unreachable!("only a record has fields"),
            },
            Expr::Make(_, case, values) => Value::Made(*case, values.iter().map(|value| self.value(value)).collect()),
            Expr::Negate(of) => {
                let of = self.int(of);
                self.checked("ssub", "0", &of)
            }
            Expr::Not(of) => {
                let of = self.bool(of);
                Value::Bool(self.temp(format!("xor i1 {of}, true")))
            }
            Expr::Binary(op @ (Op::And | Op::Or), _, left, right) => {
                let left = self.bool(left);
                let (from, rest, done) = (self.block.clone(), self.label(), self.label());
                let (yes, no) = if *op == Op::And { (&rest, &done) } else { (&done, &rest) };
                self.branch(&left, yes, no);
                self.start(rest.clone());
                let right = self.bool(right);
                let last = self.block.clone();
                self.line(format!("br label %{done}"));
                self.start(done);
                Value::Bool(self.temp(format!("phi i1 [ {}, %{from} ], [ {right}, %{last} ]", *op == Op::Or)))
            }
            Expr::Binary(op, operands, left, right) => {
                let (left, right) = (self.value(left), self.value(right));
                let (left, right, width) = match (left, right) {
                    (Value::Int(left), Value::Int(right)) => (left, right, "i64"),
                    (Value::Bool(left), Value::Bool(right)) => (left, right, "i1"),
                    (Value::Text(a, a_length), Value::Text(b, b_length)) => {
                        let same = self.same_text([a, a_length], [b, b_length]);
                        return Value::Bool(if *op == Op::Eq { same } else { self.temp(format!("xor i1 {same}, true")) });
                    }
                    _ => unreachable!("type {operands} has no operators"),
                };
                let condition = match op {
                    Op::Add => return self.checked("sadd", &left, &right),
                    Op::Sub => return self.checked("ssub", &left, &right),
                    Op::Mul => return self.checked("smul", &left, &right),
                    Op::Eq => "eq",
                    Op::Ne => "ne",
                    Op::Lt => "slt",
                    Op::Le => "sle",
                    Op::Gt => "sgt",
                    Op::Ge => "sge",
                    Op::And | Op::Or => unreachable!(),
                };
                Value::Bool(self.temp(format!("icmp {condition} {width} {left}, {right}")))
            }
        }
    }

    fn same_text(&mut self, [a, a_length]: [String; 2], [b, b_length]: [String; 2]) -> String {
        let same_length = self.temp(format!("icmp eq i64 {a_length}, {b_length}"));
        let (from, compare, done) = (self.block.clone(), self.label(), self.label());
        self.branch(&same_length, &compare, &done);
        self.start(compare.clone());
        let order = self.temp(format!("call i32 @memcmp(ptr {a}, ptr {b}, i64 {a_length})"));
        let same = self.temp(format!("icmp eq i32 {order}, 0"));
        self.line(format!("br label %{done}"));
        self.start(done);
        self.temp(format!("phi i1 [ false, %{from} ], [ {same}, %{compare} ]"))
    }
}

/// The front end made sure that nothing follows a statement that always returns.
fn returns(body: &[Stmt]) -> bool {
    body.last().is_some_and(|stmt| match stmt {
        Stmt::Const(..) => false,
        Stmt::If(branches, otherwise) => returns(otherwise) && branches.iter().all(|(_, body)| returns(body)),
        Stmt::Match(_, _, arms) => arms.iter().all(|arm| returns(&arm.body)),
        Stmt::Return(_) | Stmt::List(_) | Stmt::Refuse(_) => true,
    })
}

/// Cells in a row that can hold any value of this type. The runtime computes the same.
fn width(actor: &Actor, ty: TypeId) -> usize {
    let fields = |case: &Case| case.fields.len();
    1 + actor.types[ty].cases().iter().map(fields).max().unwrap_or(1)
}
