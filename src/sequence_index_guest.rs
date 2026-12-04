//! Closed bounded scalar collection profile; parser ported from Rust #1056.
//! Independent native IR emission. No guest aggregate escape or GC claim.
use atto_compiler::diag::{Diagnostic, Pos};
use atto_compiler::lexer::{Tok, Token};
use std::fmt::Write as _;
type R<T> = Result<T, Diagnostic>;
const MAX_CELLS: usize = 16;
const MAX_OPS: usize = 32;
// Profile-local code. Cross-backend canonical IndexError identity is pending.
pub const INDEX_PANIC: i32 = 10;

fn denial(pos: Pos) -> Diagnostic {
    Diagnostic::new(pos, "E_UNSUPPORTED", "bounded scalar sequence guest: unsupported source shape")
}
struct Cursor<'a> { tokens: &'a [Token], at: usize }
impl Cursor<'_> {
    fn pos(&self) -> Pos { self.tokens.get(self.at).map_or(Pos::default(), |t| t.pos) }
    fn peek(&self) -> &Tok { &self.tokens[self.at.min(self.tokens.len()-1)].tok }
    fn eat(&mut self, tok: Tok) -> bool {
        if *self.peek() != tok { return false; }
        if tok != Tok::Eof { self.at += 1; }
        true
    }
    fn expect(&mut self, tok: Tok) -> R<()> {
        if self.eat(tok) { Ok(()) } else { Err(denial(self.pos())) }
    }
    fn word(&mut self, word: &str) -> bool {
        if matches!(self.peek(), Tok::Ident(s) if s == word) {
            self.at += 1; true
        } else { false }
    }
    fn need(&mut self, word: &str) -> R<()> {
        if self.word(word) { Ok(()) } else { Err(denial(self.pos())) }
    }
    fn name(&mut self) -> R<String> {
        match self.peek().clone() {
            Tok::Ident(name) if !atto_compiler::parser::is_reserved(&name)
                && !matches!(name.as_str(), "main"|"int"|"Array"|"Tuple"|"tuple"|"stdio"|"_")
                && !name.starts_with("__") => {
                self.at += 1; Ok(name)
            }
            _ => Err(denial(self.pos()))
        }
    }
    fn integer(&mut self) -> R<i64> {
        let pos = self.pos();
        let neg = self.eat(Tok::Minus);
        match self.peek().clone() {
            Tok::Int(Some(v)) if v <= i64::MAX as u64 => {
                self.at += 1;
                Ok(if neg { -(v as i64) } else { v as i64 })
            }
            Tok::Int(None) if neg => { self.at += 1; Ok(i64::MIN) }
            _ => Err(Diagnostic::new(pos, "E_INTEGER_RANGE", "expected signed i64 literal")),
        }
    }
    fn result(&mut self, ty: &str) -> R<()> {
        if !self.eat(Tok::Colon) { self.expect(Tok::Arrow)?; }
        self.need(ty)
    }
    fn index(&mut self, index_name: &str) -> R<Index> {
        self.expect(Tok::LBracket)?;
        let i = if self.word(index_name) { Index::Local } else { Index::Literal(self.integer()?) };
        self.expect(Tok::RBracket)?;
        Ok(i)
    }
}
#[derive(Clone,Copy)]
enum Index { Local, Literal(i64) }
enum Op { Read(Index), Write(Index,i64), Sort { descending: bool } }
struct Closed {
    selector: String, selected: i64, cells: Vec<i64>, ops: Vec<Op>
}
fn parse(p: &mut Cursor<'_>) -> R<Closed> {
    // An ordinary private zero-argument selector; source main calls it once.
    p.need("fnc")?;
    let selector_pos = p.pos();
    let selector = p.name()?;
    if atto_compiler::check::reserved_top_level_function_name(&selector) {
        return Err(Diagnostic::new(selector_pos, "E_DUPLICATE",
            format!("'{selector}' is a builtin and cannot be redefined")));
    }
    p.expect(Tok::LParen)?; p.expect(Tok::RParen)?; p.result("int")?;
    p.expect(Tok::LBrace)?; p.need("return")?;
    let selected = p.integer()?;
    p.expect(Tok::Semi)?; p.expect(Tok::RBrace)?;
    p.need("pub")?; p.need("fnc")?; p.need("main")?;
    p.expect(Tok::LParen)?; p.expect(Tok::RParen)?; p.result("void")?;
    p.expect(Tok::LBrace)?;
    let array = if p.word("val") {
        p.need("Array")?; p.expect(Tok::Lt)?; p.need("int")?; p.expect(Tok::Gt)?;
        true
    } else { p.need("const")?; false };
    let root = p.name()?;
    if root == selector { return Err(denial(p.pos())); }
    p.expect(Tok::Assign)?;
    let close = if array { p.expect(Tok::LBracket)?; Tok::RBracket }
        else { p.need("tuple")?; p.expect(Tok::LParen)?; Tok::RParen };
    let mut cells = Vec::new();
    loop {
        if cells.len() == MAX_CELLS { return Err(denial(p.pos())); }
        cells.push(p.integer()?);
        if p.eat(close.clone()) { break; }
        p.expect(Tok::Comma)?;
    }
    p.expect(Tok::Semi)?;
    p.need("val")?; p.need("int")?;
    let index = p.name()?;
    if index == root || index == selector { return Err(denial(p.pos())); }
    p.expect(Tok::Assign)?; p.need(&selector)?;
    p.expect(Tok::LParen)?; p.expect(Tok::RParen)?; p.expect(Tok::Semi)?;
    let mut ops = Vec::new();
    while !p.word("return") {
        if ops.len() == MAX_OPS { return Err(denial(p.pos())); }
        if p.word("stdio") {
            p.expect(Tok::Dot)?; p.need("println")?;
            p.expect(Tok::LParen)?; p.need(&root)?;
            let i = p.index(&index)?;
            p.expect(Tok::RParen)?; p.expect(Tok::Semi)?;
            ops.push(Op::Read(i));
        } else if array && selector != "Integer" && root != "Integer" && index != "Integer" && p.word("Integer") {
            p.expect(Tok::Dot)?; p.need("sort")?;
            p.expect(Tok::LParen)?; p.need(&root)?;
            p.expect(Tok::RParen)?; p.expect(Tok::Semi)?;
            ops.push(Op::Sort { descending: false });
        } else if array && p.word(&root) {
            if p.eat(Tok::Dot) {
                let descending = if p.word("sort") { false }
                    else if p.word("sort_desc") { true }
                    else { return Err(denial(p.pos())); };
                p.expect(Tok::LParen)?; p.expect(Tok::RParen)?; p.expect(Tok::Semi)?;
                ops.push(Op::Sort { descending });
            } else {
                let i = p.index(&index)?;
                p.expect(Tok::Assign)?;
                let v = p.integer()?;
                p.expect(Tok::Semi)?;
                ops.push(Op::Write(i,v));
            }
        } else { return Err(denial(p.pos())); }
    }
    p.expect(Tok::Semi)?; p.expect(Tok::RBrace)?; p.expect(Tok::Eof)?;
    if ops.is_empty() { return Err(denial(p.pos())); }
    Ok(Closed{selector,selected,cells,ops})
}

fn build(c:Closed)->String {
    let n=c.cells.len();
    let mut out=String::from("@.fmt = private unnamed_addr constant [6 x i8] c\"%lld\\0A\\00\"\ndeclare i32 @printf(ptr, ...)\n\n");
    // Source selector has no effects or captures. Preserve a real typed call.
    // No source identifier enters emitted LLVM names.
    let _ = writeln!(out,"define internal i64 @seq_selector() {{\nentry:\n  ret i64 {}\n}}", c.selected);
    let _ = &c.selector;
    out.push_str("define hidden i32 @atto_sequence_run(i64 %selected) {\nentry:\n");
    for (i,v) in c.cells.iter().enumerate() {
        let _=writeln!(out,"  %cell{i} = alloca i64, align 8\n  store i64 {v}, ptr %cell{i}, align 8");
    }
    for (k,op) in c.ops.into_iter().enumerate() {
        let (index,write)=match op {
            Op::Read(i)=>(i,None),
            Op::Write(i,v)=>(i,Some(v)),
            Op::Sort { descending } => {
                // Fixed strict adjacent compare-exchanges, no dynamic indexing,
                // subtraction, host sorting, or additional guest allocation.
                let pred = if descending { "slt" } else { "sgt" };
                for pass in 1..n {
                    for j in 0..n-pass {
                        let right = j+1;
                        let s = format!("sort{k}_{pass}_{j}");
                        let _=writeln!(out,"  %{s}_a = load i64, ptr %cell{j}, align 8\n  %{s}_b = load i64, ptr %cell{right}, align 8\n  %{s}_swap = icmp {pred} i64 %{s}_a, %{s}_b\n  %{s}_left = select i1 %{s}_swap, i64 %{s}_b, i64 %{s}_a\n  %{s}_right = select i1 %{s}_swap, i64 %{s}_a, i64 %{s}_b\n  store i64 %{s}_left, ptr %cell{j}, align 8\n  store i64 %{s}_right, ptr %cell{right}, align 8");
                    }
                }
                continue;
            }
        };
        let raw=match index {Index::Local=>"%selected".to_string(),Index::Literal(v)=>v.to_string()};
        // Full-width signed checks dominate all writes and guest output.
        let _=writeln!(out,"  %lo{k} = icmp sge i64 {raw}, 0\n  %hi{k} = icmp slt i64 {raw}, {n}\n  %ok{k} = and i1 %lo{k}, %hi{k}\n  br i1 %ok{k}, label %dispatch{k}, label %index_denied\ndispatch{k}:\n  switch i64 {raw}, label %index_denied [");
        for i in 0..n { let _=writeln!(out,"    i64 {i}, label %op{k}_cell{i}"); }
        out.push_str("  ]\n");
        for i in 0..n {
            let _=writeln!(out,"op{k}_cell{i}:");
            if let Some(v)=write {
                let _=writeln!(out,"  store i64 {v}, ptr %cell{i}, align 8");
            } else {
                let _=writeln!(out,"  %value{k}_{i} = load i64, ptr %cell{i}, align 8\n  %print{k}_{i} = call i32 (ptr, ...) @printf(ptr @.fmt, i64 %value{k}_{i})");
            }
            let _=writeln!(out,"  br label %next{k}");
        }
        let _=writeln!(out,"next{k}:");
    }
    let _=writeln!(out,"  ret i32 0\nindex_denied:\n  ret i32 {INDEX_PANIC}\n}}");
    out.push_str("define i32 @main() {\nentry:\n  %selected = call i64 @seq_selector()\n  %status = call i32 @atto_sequence_run(i64 %selected)\n  ret i32 %status\n}\n");
    out
}
pub fn try_lower(tokens:&[Token])->R<Option<String>> {
    let has_index=tokens.windows(2).any(|w|matches!((&w[0].tok,&w[1].tok),
        (Tok::Ident(_),Tok::LBracket)));
    let has_sequence=tokens.windows(2).any(|w|matches!((&w[0].tok,&w[1].tok),
        (Tok::Ident(s),Tok::Lt) if s=="Array") ||
        matches!((&w[0].tok,&w[1].tok),(Tok::Ident(s),Tok::LParen) if s=="tuple"));
    // Only the closed two-function, void-main lane is a candidate. A broader
    // shape must retain the ordinary compiler's existing diagnostics.
    let void_main=tokens.windows(6).any(|w|matches!(
        (&w[0].tok,&w[1].tok,&w[2].tok,&w[3].tok,&w[4].tok,&w[5].tok),
        (Tok::Ident(a),Tok::Ident(b),Tok::LParen,Tok::RParen,Tok::Colon|Tok::Arrow,Tok::Ident(c))
        if a=="fnc"&&b=="main"&&c=="void"));
    if !has_index||!has_sequence||!void_main { return Ok(None); }
    Ok(Some(build(parse(&mut Cursor{tokens,at:0})?)))
}
