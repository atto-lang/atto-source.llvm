//! Hosted, closed Array<float> guest. All offsets are checked before IR
//! publication. No guest identifier is interpolated into the emitted IR.
use atto_compiler::lexer::{Tok, Token};
use std::fmt::Write as _;
type R<T> = Result<T, String>;

struct Lower<'a> {
    tokens: &'a [Token],
    at: usize,
    owner: String,
    selector: Option<String>,
    checked: bool,
    len: usize,
    ir: String,
    next: usize,
    budget: usize,
}
impl Lower<'_> {
    fn peek(&self) -> &Tok {
        self.tokens.get(self.at).map_or(&Tok::Eof, |t| &t.tok)
    }
    fn eat(&mut self, t: Tok) -> bool {
        if self.peek() == &t {
            self.at += 1;
            true
        } else {
            false
        }
    }
    fn require(&mut self, t: Tok) -> R<()> {
        if self.eat(t) {
            Ok(())
        } else {
            Err(format!("E_LAYOUT_SYNTAX: unexpected token at {}", self.at))
        }
    }
    fn word(&mut self, s: &str) -> bool {
        self.eat(Tok::Ident(s.into()))
    }
    fn integer(&mut self) -> R<i64> {
        let neg = self.eat(Tok::Minus);
        let n = match self.peek() {
            Tok::Int(Some(v)) if *v <= i64::MAX as u64 => {
                if neg {
                    -(*v as i64)
                } else {
                    *v as i64
                }
            }
            Tok::Int(None) if neg => i64::MIN,
            _ => return Err("E_LAYOUT_TYPE: expected signed integer".into()),
        };
        self.at += 1;
        Ok(n)
    }
    fn literal(&mut self) -> R<String> {
        let neg = self.eat(Tok::Minus);
        let Tok::Float(bits) = self.peek() else {
            return Err("E_LAYOUT_TYPE: expected explicit float".into());
        };
        let v = f64::from_bits(*bits);
        if !v.is_finite() {
            return Err("E_LAYOUT_TYPE: nonfinite literal".into());
        }
        self.at += 1;
        Ok(format!("0x{:016X}", (if neg { -v } else { v }).to_bits()))
    }
    fn index(&mut self, read: bool) -> R<String> {
        self.require(Tok::Ident(self.owner.clone()))?;
        let end = if read && self.eat(Tok::Dot) {
            self.require(Tok::Ident("get".into()))?;
            self.require(Tok::LParen)?;
            Tok::RParen
        } else {
            self.require(Tok::LBracket)?;
            Tok::RBracket
        };
        if matches!(self.peek(),Tok::Ident(n) if self.selector.as_ref()==Some(n)) {
            self.at += 1;
            self.require(end)?;
            // This closed profile has only early returns. The first dynamic
            // access dominates subsequent accesses, but not earlier returns.
            if !self.checked {
                writeln!(self.ir,"  %valid = icmp ult i64 %index, {}\n  br i1 %valid, label %inside, label %bounds\nbounds:\n  store i64 1, ptr %status, align 8\n  ret i64 0\ninside:\n  %cellRuntime = getelementptr inbounds [{} x double], ptr %buf, i64 0, i64 %index",self.len,self.len).unwrap();
                self.checked = true;
            }
            return Ok("Runtime".into());
        }
        let i = self.integer()?;
        self.require(end)?;
        if i < 0 || i >= self.len as i64 {
            return Err("E_LAYOUT_BOUNDS: index outside logical length".into());
        }
        Ok(i.to_string())
    }
    fn value(&mut self, expr: String) -> String {
        let name = format!("%v{}", self.next);
        self.next += 1;
        writeln!(self.ir, "  {name} = {expr}").unwrap();
        name
    }
    fn spend(&mut self) -> R<()> {
        self.budget = self
            .budget
            .checked_sub(1)
            .ok_or("E_SOURCE_LIMIT: expression nodes")?;
        Ok(())
    }
    fn expr(&mut self, depth: usize, min: u8) -> R<String> {
        if depth >= 32 {
            return Err("E_SOURCE_LIMIT: expression depth".into());
        }
        self.spend()?;
        let mut lhs = if self.eat(Tok::Minus) {
            let x = self.expr(depth + 1, 3)?;
            self.value(format!("fneg double {x}"))
        } else if self.eat(Tok::LParen) {
            let x = self.expr(depth + 1, 0)?;
            self.require(Tok::RParen)?;
            x
        } else if matches!(self.peek(),Tok::Ident(n) if n==&self.owner) {
            let i = self.index(true)?;
            self.value(format!("load double, ptr %cell{i}, align 8"))
        } else {
            self.literal()?
        };
        loop {
            let (op, prec) = match self.peek() {
                Tok::Plus => ("fadd", 1),
                Tok::Minus => ("fsub", 1),
                Tok::Star => ("fmul", 2),
                _ => break,
            };
            if prec < min {
                break;
            }
            self.spend()?;
            self.at += 1;
            let rhs = self.expr(depth + 1, prec + 1)?;
            lhs = self.value(format!("{op} double {lhs}, {rhs}"));
        }
        Ok(lhs)
    }
    fn lower(mut self) -> R<String> {
        let mut cells = Vec::new();
        while !self.eat(Tok::RBracket) {
            if cells.len() == 256 {
                return Err("E_SOURCE_LIMIT: float cells".into());
            }
            cells.push(self.literal()?);
            if !self.eat(Tok::Comma) {
                self.require(Tok::RBracket)?;
                break;
            }
        }
        self.require(Tok::Semi)?;
        self.len = cells.len();
        // Private hosted test ABI, status is separate from every i64 result.
        if self.selector.is_some() {
            self.ir.push_str("define i64 @atto_fp64_probe(i64 %index, ptr %status) {\nentry:\n  store i64 0, ptr %status, align 8\n");
        } else {
            self.ir.push_str("define i64 @atto_fp64_run() {\nentry:\n");
        }
        writeln!(self.ir, "  %buf = alloca [{} x double], align 8", self.len).unwrap();
        for (i, v) in cells.iter().enumerate() {
            writeln!(self.ir,"  %cell{i} = getelementptr inbounds [{} x double], ptr %buf, i64 0, i64 {i}\n  store double {v}, ptr %cell{i}, align 8",self.len).unwrap();
        }
        let mut step = 0;
        while !self.word("return") {
            if step == 1024 {
                return Err("E_SOURCE_LIMIT: float operations".into());
            }
            self.budget = 128;
            let prefix = self.word("do");
            if prefix || self.word("if") {
                if prefix {
                    self.require(Tok::Ident("if".into()))?;
                }
                let a = self.expr(0, 0)?;
                let cmp = if self.word("neq") || self.eat(Tok::NotEq) {
                    "une"
                } else if self.word("eq") || self.eat(Tok::EqEq) {
                    "oeq"
                } else {
                    return Err("E_LAYOUT_SYNTAX: expected float equality".into());
                };
                let b = self.expr(0, 0)?;
                let braced = !prefix && self.eat(Tok::LBrace);
                // Bare 'then' remains available for migration.
                if prefix || (!braced && !self.word("do")) {
                    self.require(Tok::Ident("then".into()))?;
                }
                self.require(Tok::Ident("return".into()))?;
                let rc = self.integer()?;
                self.require(Tok::Semi)?;
                if braced {
                    self.require(Tok::RBrace)?;
                } else {
                    self.require(Tok::Ident("fi".into()))?;
                }
                let cond = self.value(format!("fcmp {cmp} double {a}, {b}"));
                writeln!(self.ir,"  br i1 {cond}, label %stop{step}, label %next{step}\nstop{step}:\n  ret i64 {rc}\nnext{step}:").unwrap();
            } else {
                let i = self.index(false)?;
                self.require(Tok::Assign)?;
                let v = self.expr(0, 0)?;
                self.require(Tok::Semi)?;
                writeln!(self.ir, "  store double {v}, ptr %cell{i}, align 8").unwrap();
            }
            step += 1;
        }
        let rc = self.integer()?;
        self.require(Tok::Semi)?;
        self.require(Tok::RBrace)?;
        self.require(Tok::Eof)?;
        writeln!(self.ir, "  ret i64 {rc}\n}}").unwrap();
        if self.selector.is_some() {
            return Ok(self.ir);
        }
        self.ir.push_str("define i32 @main() {\nentry:\n  %x = call i64 @atto_fp64_run()\n  %code = trunc i64 %x to i32\n  ret i32 %code\n}\n");
        Ok(self.ir)
    }
}

pub fn try_lower(tokens: &[Token]) -> R<Option<String>> {
    let mut p = Lower {
        tokens,
        at: 0,
        owner: String::new(),
        selector: None,
        checked: false,
        len: 0,
        ir: String::new(),
        next: 0,
        budget: 0,
    };
    p.word("pub");
    if !p.word("fnc") {
        return Ok(None);
    }
    if p.word("probe") {
        if !p.eat(Tok::LParen) || !p.word("int") {
            return Ok(None);
        }
        let Tok::Ident(name) = p.peek() else {
            return Ok(None);
        };
        p.selector = Some(name.clone());
        p.at += 1;
    } else if !(p.word("main") && p.eat(Tok::LParen)) {
        return Ok(None);
    }
    if !(p.eat(Tok::RParen)
        && (p.eat(Tok::Colon) || p.eat(Tok::Arrow))
        && p.word("int")
        && p.eat(Tok::LBrace)
        && p.word("val")
        && p.word("Array")
        && p.eat(Tok::Lt)
        && p.word("float")
        && p.eat(Tok::Gt))
    {
        return Ok(None);
    }
    let Tok::Ident(name) = p.peek() else {
        return Err("E_LAYOUT_SYNTAX: missing array name".into());
    };
    if name == "_" || atto_compiler::parser::is_reserved(name) {
        return Err("E_RESERVED: invalid array name".into());
    }
    if let Some(s) = &p.selector {
        if s == name || s == "_" || atto_compiler::parser::is_reserved(s) {
            return Err("E_RESERVED: invalid selector".into());
        }
    }
    p.owner = name.clone();
    p.at += 1;
    p.require(Tok::Assign)?;
    p.require(Tok::LBracket)?;
    p.lower().map(Some)
}

#[cfg(test)]
mod tests {
    use super::super::compile_ir;
    #[test]
    fn fp64_storage() {
        let s="pub fnc main(): int { val Array<float> w = [0.5, 2.0]; w[0] = w[0] * w.get(1); if w[0] neq 1.0 then return 7; fi return 42; }";
        let ir = compile_ir(s).unwrap();
        for canonical in [
            s.replace(" then ", " do "),
            s.replace("if w", "do if w"),
            s.replace(" then ", " { ").replace(" fi ", " } "),
        ] {
            assert_eq!(compile_ir(&canonical).unwrap(), ir);
        }
        for malformed in [
            s.replace("if w", "do if w").replace(" then ", " do "),
            s.replace(" then ", " { "),
            s.replace(" then ", " { ").replace(" fi ", " } fi "),
        ] {
            assert!(compile_ir(&malformed).is_err());
        }
        for op in [
            "alloca [2 x double]",
            "load double",
            "store double",
            "fmul double",
            "fcmp une double",
        ] {
            assert!(ir.contains(op));
        }
        assert!(!ir.contains(" fast "));
        for bad in ["-1", "2", "4294967296"] {
            assert!(compile_ir(&s.replace("get(1)", &format!("get({bad})")))
                .unwrap_err()
                .contains("E_LAYOUT_BOUNDS"));
            assert!(compile_ir(&s.replace("w[0] =", &format!("w[{bad}] =")))
                .unwrap_err()
                .contains("E_LAYOUT_BOUNDS"));
        }
        for bad in [
            s.replace("0.5", "1"),
            s.replace("w.get", "foreign.get"),
            s.replace("w[0] =", "foreign[0] ="),
            s.to_owned() + " fnc other(): int { return 1; }",
        ] {
            assert!(compile_ir(&bad).is_err());
        }
    }
}
