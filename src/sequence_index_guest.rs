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
    fn cell(&mut self, boolean_cells: bool) -> R<i64> {
        if !boolean_cells { return self.integer(); }
        if self.word("false") { Ok(0) } else if self.word("true") { Ok(1) }
        else { Err(denial(self.pos())) }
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
    selector: String, selected: i64, cells: Vec<i64>, ops: Vec<Op>, boolean_cells: bool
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
    let mut boolean_cells = false;
    let array = if p.word("val") {
        p.need("Array")?; p.expect(Tok::Lt)?;
        boolean_cells = p.word("bool"); if !boolean_cells { p.need("int")?; }
        p.expect(Tok::Gt)?;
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
        cells.push(p.cell(boolean_cells)?);
        if p.eat(close.clone()) { break; }
        p.expect(Tok::Comma)?;
    }
    p.expect(Tok::Semi)?;
    p.need("val")?; p.need("int")?;
    let index = p.name()?;
    if index == root || index == selector { return Err(denial(p.pos())); }
    p.expect(Tok::Assign)?; p.need(&selector)?;
    p.expect(Tok::LParen)?; p.expect(Tok::RParen)?; p.expect(Tok::Semi)?;
    let namespace = if boolean_cells { "Boolean" } else { "Integer" };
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
        } else if array && selector != namespace && root != namespace && index != namespace && p.word(namespace) {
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
                let v = p.cell(boolean_cells)?;
                p.expect(Tok::Semi)?;
                ops.push(Op::Write(i,v));
            }
        } else { return Err(denial(p.pos())); }
    }
    p.expect(Tok::Semi)?; p.expect(Tok::RBrace)?; p.expect(Tok::Eof)?;
    if ops.is_empty() { return Err(denial(p.pos())); }
    Ok(Closed{selector,selected,cells,ops,boolean_cells})
}

fn build(c:Closed)->String {
    let n=c.cells.len();
    let (ty,align) = if c.boolean_cells { ("i8",1) } else { ("i64",8) };
    let mut out = if c.boolean_cells {
        String::from("@.true = private unnamed_addr constant [5 x i8] c\"true\\00\"\n@.false = private unnamed_addr constant [6 x i8] c\"false\\00\"\ndeclare i32 @puts(ptr)\n\n")
    } else { String::from("@.fmt = private unnamed_addr constant [6 x i8] c\"%lld\\0A\\00\"\ndeclare i32 @printf(ptr, ...)\n\n") };
    // Source selector has no effects or captures. Preserve a real typed call.
    // No source identifier enters emitted LLVM names.
    let _ = writeln!(out,"define internal i64 @seq_selector() {{\nentry:\n  ret i64 {}\n}}", c.selected);
    let _ = &c.selector;
    out.push_str("define hidden i32 @atto_sequence_run(i64 %selected) {\nentry:\n");
    for (i,v) in c.cells.iter().enumerate() {
        let _=writeln!(out,"  %cell{i} = alloca {ty}, align {align}\n  store {ty} {v}, ptr %cell{i}, align {align}");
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
                        let _=writeln!(out,"  %{s}_a = load {ty}, ptr %cell{j}, align {align}\n  %{s}_b = load {ty}, ptr %cell{right}, align {align}\n  %{s}_swap = icmp {pred} {ty} %{s}_a, %{s}_b\n  %{s}_left = select i1 %{s}_swap, {ty} %{s}_b, {ty} %{s}_a\n  %{s}_right = select i1 %{s}_swap, {ty} %{s}_a, {ty} %{s}_b\n  store {ty} %{s}_left, ptr %cell{j}, align {align}\n  store {ty} %{s}_right, ptr %cell{right}, align {align}");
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
                let _=writeln!(out,"  store {ty} {v}, ptr %cell{i}, align {align}");
            } else if c.boolean_cells {
                let _=writeln!(out,"  %value{k}_{i} = load i8, ptr %cell{i}, align 1\n  %truth{k}_{i} = icmp eq i8 %value{k}_{i}, 1\n  %text{k}_{i} = select i1 %truth{k}_{i}, ptr @.true, ptr @.false\n  %print{k}_{i} = call i32 @puts(ptr %text{k}_{i})");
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
enum GrowOp { Add(i64), Read(Index), Write(Index,i64), Size }
fn parse_growing(p:&mut Cursor<'_>)->R<(i64,Vec<GrowOp>)>{
    p.need("fnc")?;
    let selector=p.name()?;
    if atto_compiler::check::reserved_top_level_function_name(&selector){return Err(denial(p.pos()));}
    p.expect(Tok::LParen)?;p.expect(Tok::RParen)?;p.result("int")?;
    p.expect(Tok::LBrace)?;p.need("return")?;let selected=p.integer()?;
    p.expect(Tok::Semi)?;p.expect(Tok::RBrace)?;
    p.need("pub")?;p.need("fnc")?;p.need("main")?;
    p.expect(Tok::LParen)?;p.expect(Tok::RParen)?;p.result("void")?;p.expect(Tok::LBrace)?;
    p.need("let")?;p.need("mut")?;p.need("Array")?;p.expect(Tok::Lt)?;p.need("int")?;p.expect(Tok::Gt)?;
    let root=p.name()?;if root==selector{return Err(denial(p.pos()));}
    p.expect(Tok::Assign)?;p.need("new")?;p.need("Array")?;p.expect(Tok::Lt)?;p.need("int")?;p.expect(Tok::Gt)?;
    p.expect(Tok::LParen)?;p.expect(Tok::RParen)?;p.expect(Tok::Semi)?;
    p.need("val")?;p.need("int")?;let index=p.name()?;
    if index==root||index==selector{return Err(denial(p.pos()));}
    p.expect(Tok::Assign)?;p.need(&selector)?;p.expect(Tok::LParen)?;p.expect(Tok::RParen)?;p.expect(Tok::Semi)?;
    let mut ops=Vec::new();
    while !p.word("return"){
        if ops.len()==MAX_OPS{return Err(denial(p.pos()));}
        let print=p.word("stdio");
        if print{p.expect(Tok::Dot)?;p.need("println")?;p.expect(Tok::LParen)?;}
        p.need(&root)?;p.expect(Tok::Dot)?;
        let op=if print&&p.word("size"){GrowOp::Size}
        else if !print&&p.word("add"){p.expect(Tok::LParen)?;let v=p.integer()?;p.expect(Tok::RParen)?;GrowOp::Add(v)}
        else{
            p.need(if print{"get"}else{"set"})?;p.expect(Tok::LParen)?;
            let i=if p.word(&index){Index::Local}else{Index::Literal(p.integer()?)};
            let op=if print{GrowOp::Read(i)}else{p.expect(Tok::Comma)?;GrowOp::Write(i,p.integer()?)};
            p.expect(Tok::RParen)?;op
        };
        if print{p.expect(Tok::RParen)?;}p.expect(Tok::Semi)?;ops.push(op);
    }
    p.expect(Tok::Semi)?;p.expect(Tok::RBrace)?;p.expect(Tok::Eof)?;
    if ops.is_empty(){return Err(denial(p.pos()));}Ok((selected,ops))
}



fn build_growing(selected:i64,ops:Vec<GrowOp>,host:bool)->String{
    // No source names enter the emitted IR. Fixed backing, runtime metadata;
    // no malloc or external allocator. This synchronous profile owns each frame.
    let mut out=String::from(r#"@.fmt = private unnamed_addr constant [6 x i8] c"%lld\0A\00"
declare i32 @printf(ptr, ...)
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
define internal i1 @array_add(ptr %cells, ptr %len, ptr %cap, ptr %base, ptr %used, i32 %budget, i64 %value) {
entry:
  %l = load i32, ptr %len
  %c = load i32, ptr %cap
  %full = icmp eq i32 %l, %c
  br i1 %full, label %grow, label %append
grow:
  %max = icmp eq i32 %c, 16
  %next = shl i32 %c, 1
  %u = load i32, ptr %used
  %end = add i32 %u, %next
  %charge = shl i32 %end, 3
  %budget_bad = icmp ugt i32 %charge, %budget
  %backing_bad = icmp ugt i32 %end, 31
  %bad0 = or i1 %max, %budget_bad
  %bad = or i1 %bad0, %backing_bad
  br i1 %bad, label %deny, label %relocate
relocate:
  %old = load i32, ptr %base
  %src = getelementptr i64, ptr %cells, i32 %old
  %dest = getelementptr i64, ptr %cells, i32 %u
  %bytes32 = shl i32 %c, 3
  %bytes = zext i32 %bytes32 to i64
  call void @llvm.memcpy.p0.p0.i64(ptr %dest, ptr %src, i64 %bytes, i1 false)
  call void @llvm.memset.p0.i64(ptr %src, i8 0, i64 %bytes, i1 false)
  store i32 %u, ptr %base
  store i32 %end, ptr %used
  store i32 %next, ptr %cap
  br label %append
append:
  %b = load i32, ptr %base
  %offset = add i32 %b, %l
  %slot = getelementptr i64, ptr %cells, i32 %offset
  store i64 %value, ptr %slot, align 8
  %nl = add i32 %l, 1
  store i32 %nl, ptr %len
  ret i1 true
deny:
  ret i1 false
}
"#);
    if host {out.push_str(r#"define i32 @atto_growing_array_host_run(i64 %selected, i32 %budget, ptr %cells, i64 %extent) {
entry:
  %null = icmp eq ptr %cells, null
  %wrong_size = icmp ne i64 %extent, 248
  %bits = ptrtoint ptr %cells to i64
  %low = and i64 %bits, 7
  %unaligned = icmp ne i64 %low, 0
  %bad_pointer = or i1 %null, %unaligned
  %bad_extent = or i1 %wrong_size, %bad_pointer
  br i1 %bad_extent, label %bad_budget, label %check_budget
check_budget:
"#);} else {out.push_str("define hidden i32 @atto_growing_array_run(i64 %selected, i32 %budget) {\nentry:\n");}
    out.push_str(r#"
  %small = icmp slt i32 %budget, 8
  %large = icmp sgt i32 %budget, 248
  %bad = or i1 %small, %large
  br i1 %bad, label %bad_budget, label %init
bad_budget:
  ret i32 12
init:
"#);
    if !host {out.push_str("  %cells = alloca [31 x i64], align 8\n");}
    out.push_str(r#"  %len = alloca i32, align 4
  %cap = alloca i32, align 4
  %base = alloca i32, align 4
  %used = alloca i32, align 4
  call void @llvm.memset.p0.i64(ptr %cells, i8 0, i64 248, i1 false)
  store i32 0, ptr %len
  store i32 1, ptr %cap
  store i32 0, ptr %base
  store i32 1, ptr %used
"#);
    for (k,op) in ops.into_iter().enumerate(){
        match op {
            GrowOp::Add(v)=>{
                let _=writeln!(out,"  %ok{k} = call i1 @array_add(ptr %cells, ptr %len, ptr %cap, ptr %base, ptr %used, i32 %budget, i64 {v})\n  br i1 %ok{k}, label %next{k}, label %budget_denied\nnext{k}:");
            }
            GrowOp::Size=>{
                let _=writeln!(out,"  %len{k} = load i32, ptr %len\n  %size{k} = zext i32 %len{k} to i64\n  %print{k} = call i32 (ptr, ...) @printf(ptr @.fmt, i64 %size{k})");
            }
            GrowOp::Read(i)|GrowOp::Write(i,_)=>{
                let raw=match i{Index::Local=>"%selected".to_string(),Index::Literal(v)=>v.to_string()};
                let _=writeln!(out,"  %l{k} = load i32, ptr %len\n  %wide{k} = zext i32 %l{k} to i64\n  %lo{k} = icmp sge i64 {raw}, 0\n  %hi{k} = icmp slt i64 {raw}, %wide{k}\n  %ok{k} = and i1 %lo{k}, %hi{k}\n  br i1 %ok{k}, label %access{k}, label %index_denied\naccess{k}:\n  %idx{k} = trunc i64 {raw} to i32\n  %base{k} = load i32, ptr %base\n  %offset{k} = add i32 %base{k}, %idx{k}\n  %slot{k} = getelementptr i64, ptr %cells, i32 %offset{k}");
                if let GrowOp::Write(_,v)=op{
                    let _=writeln!(out,"  store i64 {v}, ptr %slot{k}, align 8");
                }else{
                    let _=writeln!(out,"  %value{k} = load i64, ptr %slot{k}, align 8\n  %print{k} = call i32 (ptr, ...) @printf(ptr @.fmt, i64 %value{k})");
                }
            }
        }
    }
    out.push_str("  call void @llvm.memset.p0.i64(ptr %cells, i8 0, i64 248, i1 false)\n  ret i32 0\nindex_denied:\n  call void @llvm.memset.p0.i64(ptr %cells, i8 0, i64 248, i1 false)\n  ret i32 10\nbudget_denied:\n  call void @llvm.memset.p0.i64(ptr %cells, i8 0, i64 248, i1 false)\n  ret i32 12\n}\n");
    if !host {let _=writeln!(out,"define i32 @main() {{\nentry:\n  %status = call i32 @atto_growing_array_run(i64 {selected}, i32 248)\n  ret i32 %status\n}}");}
    out
}

pub fn try_lower(tokens:&[Token])->R<Option<String>> {

    let empty=tokens.windows(16).any(|w|matches!(
        (&w[0].tok,&w[1].tok,&w[2].tok,&w[3].tok,&w[4].tok,&w[5].tok,&w[6].tok,&w[7].tok,
         &w[8].tok,&w[9].tok,&w[10].tok,&w[11].tok,&w[12].tok,&w[13].tok,&w[14].tok,&w[15].tok),
        (Tok::Ident(a),Tok::Ident(b),Tok::Ident(c),Tok::Lt,Tok::Ident(d),Tok::Gt,Tok::Ident(_),Tok::Assign,
         Tok::Ident(e),Tok::Ident(f),Tok::Lt,Tok::Ident(_),Tok::Gt,Tok::LParen,Tok::RParen,Tok::Semi)
        if a=="let"&&b=="mut"&&c=="Array"&&d=="int"&&e=="new"&&f=="Array"))
        && matches!(tokens.first().map(|x|&x.tok),Some(Tok::Ident(w)) if w=="fnc");
    if empty{
        let (selected,ops)=parse_growing(&mut Cursor{tokens,at:0})?;
        return Ok(Some(build_growing(selected,ops,false)));
    }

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

/// Explicit trusted host backing profile. Caller owns a live aligned 248-byte extent.
pub fn lower_growing_host(tokens:&[Token])->R<String>{
    let (selected,ops)=parse_growing(&mut Cursor{tokens,at:0})?;
    Ok(build_growing(selected,ops,true))
}
