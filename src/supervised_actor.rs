//! Closed actor lifecycle profile. No fallback for unrecognized tokens.
use atto_compiler::primitive_spelling::canonical_after;
use std::collections::VecDeque;

type Result<T> = std::result::Result<T, &'static str>;
struct Tokens<'a>(VecDeque<&'a str>);
impl<'a> Tokens<'a> {
    fn lex(src: &'a str) -> Result<Self> {
        if src.len() > 65536 || !src.is_ascii() {
            return Err("E_SOURCE");
        }
        let mut tokens = VecDeque::new();
        for line in src.split(['\r', '\n']) {
            let mut s = line.split_once("//").map_or(line, |p| p.0);
            while !s.is_empty() {
                s = s.trim_start();
                if s.is_empty() {
                    break;
                }
                if let Some(rest) = s.strip_prefix("->") {
                    tokens.push_back("->");
                    s = rest;
                    continue;
                }
                if let Some(rest) = s.strip_prefix("critical-write") {
                    tokens.push_back("critical-write");
                    s = rest;
                    continue;
                }
                // Only `stop!` is reserved; bare `stop` is a name.
                if let Some(rest) = s.strip_prefix("stop!") {
                    if !rest.is_empty() && !rest.starts_with(|c: char| c.is_ascii_whitespace()) {
                        return Err("E_BANG_KEYWORD_WHITESPACE");
                    }
                    tokens.push_back("stop!");
                    s = rest;
                    continue;
                }
                let n = s
                    .bytes()
                    .take_while(|c| c.is_ascii_alphanumeric() || *c == b'_')
                    .count()
                    .max(1);
                tokens.push_back(canonical_after(tokens.back().copied(), &s[..n]));
                s = &s[n..];
            }
        }
        Ok(Self(tokens))
    }
    fn next(&mut self) -> Result<&'a str> {
        self.0.pop_front().ok_or("E_END")
    }
    fn accept(&mut self, t: &str) -> bool {
        if self.0.front() == Some(&t) {
            self.0.pop_front();
            true
        } else {
            false
        }
    }
    fn require(&mut self, s: &str) -> Result<()> {
        for t in s.split_ascii_whitespace() {
            if !self.accept(t) {
                return Err("E_UNSUPPORTED_ACTOR_PROFILE");
            }
        }
        Ok(())
    }
    fn name(&mut self) -> Result<&'a str> {
        let s = self.next()?;
        let reserved = "define serial actor receive main end return spawn val with under self \
                        await pub async routine supervisor int void workers stdio cpu gpu quantum \
                        true false if else mut const let task suspends raise throw panic ActorMail \
                        state handle_state critical-write";
        if !s.as_bytes()[0].is_ascii_alphabetic()
            || reserved.split_ascii_whitespace().any(|w| w == s)
        {
            return Err("E_NAME");
        }
        Ok(s)
    }
    fn spawn(&mut self, ty: &str, worker: &str) -> Result<()> {
        self.require("= spawn")?;
        if self.name()? != ty {
            return Err("E_ACTOR");
        }
        self.require("( )")?;
        if self.accept("under") {
            self.require("workers")?
        } else if self.accept("with") {
            self.require("{ supervisor = workers ; }")?
        } else {
            return Err("E_SUPERVISOR_REQUIRED");
        }
        self.require("; await")?;
        self.require(worker)?;
        self.require(". get_ready ( ) ;")?;
        Ok(())
    }
    fn number(&mut self) -> Result<i64> {
        let t = self.next()?;
        if t.len() > 1 && t.starts_with('0') {
            return Err("E_LITERAL");
        }
        t.parse().map_err(|_| "E_LITERAL")
    }
}
#[derive(Debug)]
enum Plan {
    Counter {
        initial: i64,
        inputs: Vec<i64>,
    },
    Chain {
        serial: bool,
        stages: usize,
        input: i64,
        delta: i64,
    },
}
fn parse(src: &str) -> Result<Plan> {
    let mut p = Tokens::lex(src)?;
    p.require("define")?;
    let serial = p.accept("serial");
    p.require("actor")?;
    let ty = p.name()?;
    p.require("as")?;
    if p.accept("state") {
        if !serial {
            return Err("E_SERIAL_REQUIRED");
        }
        return parse_counter(p, ty);
    }
    p.require("receive ( ActorMail < int >")?;
    let mail = p.name()?;
    p.require(") : void { self . send (")?;
    if p.name()? != mail {
        return Err("E_MAIL");
    }
    p.require(". value +")?;
    let delta = p.number()?;
    p.require(") ; self . end ( ) ; return ; } end pub async routine main ( ) : void {")?;
    let mut workers = Vec::new();
    while p.accept("val") {
        if workers.len() == 8 {
            return Err("E_STAGE_LIMIT");
        }
        let worker = p.name()?;
        if workers.contains(&worker) {
            return Err("E_DUPLICATE");
        }
        p.spawn(ty, worker)?;
        workers.push(worker);
    }
    if workers.is_empty() {
        return Err("E_NO_ACTOR");
    }
    let mut replies = Vec::new();
    let mut input = 0;
    let mut value = 0;
    for &worker in &workers {
        p.require(worker)?;
        p.require(". send (")?;
        if let Some(&previous) = replies.last() {
            if p.name()? != previous {
                return Err("E_REPLY_BINDING");
            }
            p.require(". value")?;
        } else {
            input = p.number()?;
            value = input;
        }
        value = value.checked_add(delta).ok_or("E_OVERFLOW")?;
        p.require(") ; val")?;
        let reply = p.name()?;
        if workers.contains(&reply) || replies.contains(&reply) {
            return Err("E_DUPLICATE");
        }
        replies.push(reply);
        p.require("= ( await")?;
        p.require(worker)?;
        p.require(". outputs . next ( ) ) . value . unwrap ( ) ;")?;
    }
    p.require("stdio . stdout . write (")?;
    p.require(replies.last().ok_or("E_REPLY_BINDING")?)?;
    p.require(". value ) ;")?;
    for &worker in &workers {
        p.require("await")?;
        p.require(worker)?;
        p.require(". get_done ( ) ;")?;
    }
    p.require("return ; }")?;
    if !p.0.is_empty() {
        return Err("E_TRAILING");
    }
    Ok(Plan::Chain {
        serial,
        stages: workers.len(),
        input,
        delta,
    })
}

// One scoped write and one reply per turn. No guest borrow survives the reply.
fn parse_counter(mut p: Tokens<'_>, ty: &str) -> Result<Plan> {
    p.require("{ let int")?;
    let field = p.name()?;
    p.require(":")?;
    let initial = p.number()?;
    p.require("; } receive ( ActorMail < int >")?;
    let mail = p.name()?;
    p.require(") : void { val")?;
    let total = p.name()?;
    p.require("= handle_state ( critical-write |")?;
    let state = p.name()?;
    if state == mail || total == mail || total == state {
        return Err("E_DUPLICATE");
    }
    p.require(&format!("| -> {{ {state} . {field} = {state} . {field} + {mail} . value ; {state} . {field} ; }} ) ; self . send ( {total} ) ;"))?;
    p.require("return ; } end pub async routine main ( ) : void { val")?;
    let worker = p.name()?;
    p.spawn(ty, worker)?;
    let mut inputs = Vec::new();
    let mut replies = Vec::new();
    let mut bound = initial;
    while p.accept(worker) {
        if inputs.len() == 64 {
            return Err("E_TURN_LIMIT");
        }
        p.require(". send (")?;
        let input = p.number()?;
        bound = bound.checked_add(input).ok_or("E_OVERFLOW")?;
        inputs.push(input);
        p.require(") ; val")?;
        let reply = p.name()?;
        if worker == reply || replies.contains(&reply) {
            return Err("E_DUPLICATE");
        }
        replies.push(reply);
        p.require(&format!("= ( await {worker} . outputs . next ( ) ) . value . unwrap ( ) ; stdio . stdout . write ("))?;
        if p.name()? != reply {
            return Err("E_REPLY_BINDING");
        }
        p.require(". value ) ;")?;
    }
    if inputs.is_empty() {
        return Err("E_NO_TURNS");
    }
    p.require(&format!(
        "stop! {worker} ; await {worker} . get_done ( ) ; return ; }}"
    ))?;
    if !p.0.is_empty() {
        return Err("E_TRAILING");
    }
    Ok(Plan::Counter { initial, inputs })
}

fn counter_ir(initial: i64, inputs: &[i64]) -> String {
    let n = inputs.len();
    let args = inputs
        .iter()
        .map(|i| format!("i64 {i}"))
        .collect::<Vec<_>>()
        .join(", ");
    format!(
        r#"@inputs = private constant [{n} x i64] [{args}]
declare {{ i64, i1 }} @llvm.sadd.with.overflow.i64(i64, i64)
declare void @llvm.trap()
declare void @atto_supervised_ready(i32)
declare i64 @atto_actor_state_load(i32)
declare void @atto_actor_state_store(i32, i64)
declare void @atto_supervised_reply(i32, i64)
declare i32 @atto_supervised_counter(i32, ptr)

define void @atto_actor_init(i32 %kind) {{
  call void @atto_actor_state_store(i32 0, i64 {initial})
  call void @atto_supervised_ready(i32 %kind)
  ret void
}}

define void @atto_actor_receive(i32 %kind, i64 %mail, i64 %sequence) {{
  %state = call i64 @atto_actor_state_load(i32 0)
  %pair = call {{ i64, i1 }} @llvm.sadd.with.overflow.i64(i64 %state, i64 %mail)
  %overflow = extractvalue {{ i64, i1 }} %pair, 1
  br i1 %overflow, label %invalid, label %commit
invalid:
  call void @llvm.trap()
  unreachable
commit:
  %value = extractvalue {{ i64, i1 }} %pair, 0
  call void @atto_actor_state_store(i32 0, i64 %value)
  call void @atto_supervised_reply(i32 %kind, i64 %value)
  ret void
}}

define i32 @main() {{
  %status = call i32 @atto_supervised_counter(i32 {n}, ptr @inputs)
  ret i32 %status
}}
"#
    )
}

// Lower the actual mailbox payload, not the result of the static range check.
// The trusted root performs the bounded spawn/await/forward sequence.
pub fn compile(source: &str) -> Result<String> {
    let (stages, serial, input, delta) = match parse(source)? {
        Plan::Counter { initial, inputs } => return Ok(counter_ir(initial, &inputs)),
        Plan::Chain {
            stages,
            serial,
            input,
            delta,
        } => (stages, serial, input, delta),
    };
    let mode = i32::from(serial);
    Ok(format!(
        r#"declare {{ i64, i1 }} @llvm.sadd.with.overflow.i64(i64, i64)
declare void @llvm.trap()
declare void @atto_supervised_ready(i32)
declare void @atto_supervised_reply_end(i32, i64)
declare i32 @atto_supervised_run(i32, i32, i64)

define void @atto_actor_init(i32 %kind) {{
  call void @atto_supervised_ready(i32 %kind)
  ret void
}}

define void @atto_actor_receive(i32 %kind, i64 %mail, i64 %sequence) {{
  %pair = call {{ i64, i1 }} @llvm.sadd.with.overflow.i64(i64 %mail, i64 {delta})
  %overflow = extractvalue {{ i64, i1 }} %pair, 1
  br i1 %overflow, label %invalid, label %reply
invalid:
  call void @llvm.trap()
  unreachable
reply:
  %value = extractvalue {{ i64, i1 }} %pair, 0
  call void @atto_supervised_reply_end(i32 %kind, i64 %value)
  ret void
}}

define i32 @main() {{
  %status = call i32 @atto_supervised_run(i32 {stages}, i32 {mode}, i64 {input})
  ret i32 %status
}}
"#
    ))
}

#[cfg(test)]
mod tests {
    use super::*;

    const SOURCE: &str = include_str!("../tests/supervised-actor-v1/ordinary.atto");

    #[test]
    fn reserved_bindings_and_source_boundary() {
        for word in ["cpu", "gpu", "quantum"] {
            for name in ["A1", "mail", "reply", "worker"] {
                let rename = |new: &str| {
                    SOURCE
                        .replace("under workers", "under PLACEHOLDER")
                        .replace(name, new)
                        .replace("under PLACEHOLDER", "under workers")
                };
                assert_eq!(parse(&rename(word)).unwrap_err(), "E_NAME");
                assert!(parse(&rename(&format!("{word}_task"))).is_ok());
            }
        }
        assert_eq!(parse(&" ".repeat(65537)).unwrap_err(), "E_SOURCE");
        assert!(parse(&format!("{SOURCE}// tail\rspawn A1();")).is_err());
        assert!(parse(&SOURCE.replace("self.end();", "")).is_err());
        assert!(parse(&SOURCE.replace("worker.send", "other.send")).is_err());
    }

    #[test]
    fn bounded_chain_checks_late_overflow_before_publication() {
        let mut src = SOURCE.split_once("  val worker").unwrap().0.to_owned();
        for i in 0..8 {
            src += &format!("val w{i} = spawn A1() under workers; await w{i}.get_ready();");
        }
        for i in 0..8 {
            let arg = if i == 0 {
                (i64::MAX - 8).to_string()
            } else {
                format!("r{}.value", i - 1)
            };
            src += &format!(
                "w{i}.send({arg}); val r{i} = (await w{i}.outputs.next()).value.unwrap();"
            );
        }
        src += "stdio.stdout.write(r7.value);";
        for i in 0..8 {
            src += &format!("await w{i}.get_done();");
        }
        src += "return; }";
        assert!(matches!(parse(&src), Ok(Plan::Chain { stages: 8, .. })));
        let overflow = src.replace(&(i64::MAX - 8).to_string(), &(i64::MAX - 7).to_string());
        assert_eq!(compile(&overflow).unwrap_err(), "E_OVERFLOW");
        assert_eq!(
            compile(&src.replace(
                "w0.send",
                "val w8 = spawn A1() under workers; await w8.get_ready(); w0.send"
            ))
            .unwrap_err(),
            "E_STAGE_LIMIT"
        );
    }
}

#[cfg(test)]
#[test]
fn counter_rejects_rebinding_and_enforces_turn_budget() {
    let source = include_str!("../tests/supervised-actor-v1/turns/counter.atto");
    for bad in [
        source.replace("critical-write", "critical-read"),
        source.replace("s.count;", "mail.count;"),
        source.replace("|s|", "|mail|"),
        source.replace("second", "first"),
        source.replace("35", "-1"),
        source.replace("worker.send(35);", "worker.send(first.value);"),
    ] {
        assert!(compile(&bad).is_err());
    }
    let named_stop = source.replace("worker.", "stop.").replace("val worker ", "val stop ");
    assert!(compile(&named_stop.replace("stop! worker;", "stop! stop;")).is_ok());
    for bad in ["stop worker;", "stop!worker;"] {
        assert!(compile(&source.replace("stop! worker;", bad)).is_err());
    }
    let (mut prefix, tail) = source.split_once("worker.send(4);").unwrap();
    let (_, end) = tail.split_once("stop! worker;").unwrap();
    prefix = prefix.trim_end();
    let mut plan = prefix.to_owned();
    for i in 1..=65 {
        plan += &format!("worker.send(1); val r{i} = (await worker.outputs.next()).value.unwrap(); stdio.stdout.write(r{i}.value);");
        let result = compile(&format!("{plan}stop! worker;{end}"));
        if i <= 64 {
            assert!(result.is_ok());
        } else {
            assert_eq!(result.unwrap_err(), "E_TURN_LIMIT");
        }
    }
}
