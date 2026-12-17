//! UTF-8 lexer for the browser AttoLang subset.
//!
//! Follows spec chapter 16 lexical rules: case-sensitive identifiers that start
//! with a letter or `_`, `//` line comments, nesting `/* */` block comments,
//! decimal integers with `_` separators, `"..."`/`'...'` strings.
//! Floats, imaginary literals, templates and Symbols are recognised so that
//! they can be rejected with a precise diagnostic instead of a generic error.

use crate::diag::{Diagnostic, Pos};

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Tok {
    Ident(String),
    /// Decimal integer literal. `None` means it exceeds 2^63 (only valid
    /// directly after unary minus as `-9223372036854775808`).
    Int(Option<u64>),
    /// Float literal, stored as `f64::to_bits` so `Tok` stays `Eq`.
    Float(u64),
    Str(String),
    LParen,
    RParen,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    Semi,
    Comma,
    Colon,
    ColonColon,
    Arrow,
    /// Exact U+2022 BULLET for return-first callable declarations.
    Bullet,
    Dot,
    Assign,
    EqEq,
    NotEq,
    Lt,
    Le,
    Gt,
    Ge,
    Plus,
    PlusPlus,
    PlusAssign,
    Minus,
    MinusMinus,
    Star,
    /// Contiguous `yield*` delegation token; whitespace makes it two tokens.
    YieldStar,
    Slash,
    Bang,
    UnicodeNot,
    Question,
    Pipe,
    PipeGt,
    Amp,
    /// Contextual return alias at the beginning of a statement.
    Caret,
    At,
    Eof,
}

#[derive(Clone, Debug)]
pub struct Token {
    pub tok: Tok,
    pub pos: Pos,
}

pub const MAX_TOKENS: usize = 32_768;
pub const MAX_STRING_BYTES: usize = 4_096;

// Match the Java reference's CR, LF and CRLF source position semantics.
fn advance_source_position(c: char, previous_cr: &mut bool, line: &mut u32, col: &mut u32) {
    match c {
        '\r' => { *line += 1; *col = 1; }
        '\n' if *previous_cr => {}
        '\n' => { *line += 1; *col = 1; }
        _ => { *col += 1; }
    }
    *previous_cr = c == '\r';
}

pub fn lex(source: &str) -> Result<Vec<Token>, Diagnostic> {
    // Scan raw source before comments or quoted literals can hide controls.
    let (mut raw_line, mut raw_col) = (1u32, 1u32);
    let mut raw_previous_cr = false;
    for c in source.chars() {
        if matches!(c, '\u{061c}' | '\u{200e}' | '\u{200f}' | '\u{202a}'..='\u{202e}' | '\u{2066}'..='\u{2069}') {
            return Err(Diagnostic::new(Pos { line: raw_line, col: raw_col },
                "E_SOURCE_BIDI", "bidirectional Unicode control in source"));
        }
        advance_source_position(c, &mut raw_previous_cr, &mut raw_line, &mut raw_col);
    }
    let chars: Vec<char> = source.chars().collect();
    let mut out = Vec::new();
    let (mut i, mut line, mut col) = (0usize, 1u32, 1u32);
    let mut previous_cr = false;
    macro_rules! bump {
        () => {{
            advance_source_position(chars[i], &mut previous_cr, &mut line, &mut col);
            i += 1;
        }};
    }
    while i < chars.len() {
        let c = chars[i];
        let pos = Pos { line, col };
        if c == '\0' {
            return Err(Diagnostic::new(pos, "E_NUL", "NUL characters are not allowed in source"));
        }
        if matches!(c, ' ' | '\t' | '\r' | '\n' | '\u{b}' | '\u{c}') {
            bump!();
            continue;
        }
        if c == '/' && chars.get(i + 1) == Some(&'/') {
            while i < chars.len() && !matches!(chars[i], '\r' | '\n') {
                bump!();
            }
            continue;
        }
        if c == '/' && chars.get(i + 1) == Some(&'*') {
            let mut depth = 0usize;
            loop {
                if i >= chars.len() {
                    return Err(Diagnostic::new(pos, "E_COMMENT", "unterminated block comment"));
                }
                if chars[i] == '/' && chars.get(i + 1) == Some(&'*') {
                    depth += 1;
                    bump!();
                    bump!();
                } else if chars[i] == '*' && chars.get(i + 1) == Some(&'/') {
                    depth -= 1;
                    bump!();
                    bump!();
                    if depth == 0 {
                        break;
                    }
                } else {
                    bump!();
                }
            }
            continue;
        }
        if out.len() >= MAX_TOKENS {
            return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "too many tokens"));
        }
        if matches!(c, '⧖' | '∂') {
            bump!();
            out.push(Token { tok: Tok::Ident("suspends".to_owned()), pos });
            continue;
        }
        if c.is_alphabetic() || c == '_' || c == '〇' {
            let mut s = String::new();
            while i < chars.len() && (chars[i].is_alphanumeric() || chars[i] == '_' || chars[i] == '〇') {
                s.push(chars[i]);
                bump!();
            }
            // Mandatory separator for complete Atto keyword suffixes.
            // Keep != and exact !eq comparison token boundaries unchanged.
            if matches!(s.as_str(), "trap" | "throw" | "raise" | "panic" | "copy"
                | "take" | "move" | "borrow" | "share" | "pin" | "drop" | "pipe" | "rpipe" | "stop" | "expand")
                && chars.get(i) == Some(&'!')
                && chars.get(i + 1) != Some(&'=')
                && !(chars.get(i + 1) == Some(&'e') && chars.get(i + 2) == Some(&'q')
                    && chars.get(i + 3).map_or(true, |c| !c.is_alphanumeric() && *c != '_'))
            {
                let after = i + if s == "copy" && chars.get(i + 1) == Some(&'!') { 2 } else { 1 };
                if !chars.get(after).is_some_and(|c| matches!(*c, ' ' | '\t' | '\r' | '\n' | '\u{b}' | '\u{c}')) {
                    return Err(Diagnostic::new(pos, "E_BANG_KEYWORD_WHITESPACE",
                        "whitespace required after bang keyword"));
                }
            }
            // Exception-control bangs are contiguous contextual spellings.
            // Keep !eq and != intact; do not consume whitespace or alter
            // unrelated ownership-bang / boolean-not syntax.
            if matches!(s.as_str(), "trap" | "throw" | "raise" | "panic")
                && chars.get(i) == Some(&'!')
                && chars.get(i + 1) != Some(&'=')
                && !(chars.get(i + 1) == Some(&'e')
                    && chars.get(i + 2) == Some(&'q')
                    && chars.get(i + 3).map_or(true, |c| !c.is_alphanumeric() && *c != '_'))
            {
                s.push('!');
                bump!();
            }
            // Ordinary identifiers and exact comparisons remain independent.
            if matches!(s.as_str(), "checkpoint" | "fork" | "migrate" | "hibernate"
                | "restore" | "suspend" | "resume" | "terminate")
                && chars.get(i) == Some(&'!') && chars.get(i + 1) != Some(&'=')
                && !(chars.get(i + 1) == Some(&'e') && chars.get(i + 2) == Some(&'q')
                    && chars.get(i + 3).map_or(true, |c| !c.is_alphanumeric() && *c != '_'))
                && !chars.get(i + 1).is_some_and(|c| matches!(*c, ' ' | '\t' | '\r' | '\n' | '\u{b}' | '\u{c}'))
            {
                return Err(Diagnostic::new(pos, "E_BANG_KEYWORD_WHITESPACE",
                    "whitespace required after lifecycle bang"));
            }
            // Match complete adjacent identifier tokens across lexical trivia.
            if s == "fail" {
                if let Some(previous) = out.last() {
                    if matches!(&previous.tok, Tok::Ident(name) if name == "rt") {
                        return Err(Diagnostic::new(previous.pos, "E_REMOVED_RT_FAIL",
                            "use typed throw! or raise!"));
                    }
                }
            }
            // Generator delegation is a single contiguous lexical spelling.
            // Do not consume a separated star: `yield *value` is not `yield*`.
            let tok = if s == "yield" && chars.get(i) == Some(&'*') {
                bump!();
                Tok::YieldStar
            } else {
                Tok::Ident(if s == "susp" { "suspends".to_owned() } else { s })
            };
            out.push(Token { tok, pos });
            continue;
        }
        if c.is_ascii_digit() {
            let mut digits = String::new();
            while i < chars.len() && (chars[i].is_ascii_digit() || chars[i] == '_') {
                if chars[i] != '_' {
                    digits.push(chars[i]);
                }
                bump!();
            }
            if i < chars.len() && (chars[i] == 'x' || chars[i] == 'X' || chars[i] == 'b' || chars[i] == 'o') && digits == "0" {
                return Err(Diagnostic::new(
                    pos,
                    "E_INTEGER_LITERAL",
                    "only decimal integer literals are supported",
                ));
            }
            // Float literals follow the Java lexer exactly: digits '.' digits,
            // and/or an exponent e/E [+-] digits; '_' separators allowed.
            let mut floating = false;
            if i < chars.len() && chars[i] == '.' && chars.get(i + 1).is_some_and(|d| d.is_ascii_digit()) {
                floating = true;
                digits.push('.');
                bump!();
                while i < chars.len() && (chars[i].is_ascii_digit() || chars[i] == '_') {
                    if chars[i] != '_' {
                        digits.push(chars[i]);
                    }
                    bump!();
                }
            }
            if i < chars.len() && (chars[i] == 'e' || chars[i] == 'E') {
                floating = true;
                digits.push('e');
                bump!();
                if i < chars.len() && (chars[i] == '+' || chars[i] == '-') {
                    digits.push(chars[i]);
                    bump!();
                }
                if !(i < chars.len() && chars[i].is_ascii_digit()) {
                    return Err(Diagnostic::new(pos, "E_FLOAT_LITERAL", "malformed exponent"));
                }
                while i < chars.len() && (chars[i].is_ascii_digit() || chars[i] == '_') {
                    if chars[i] != '_' {
                        digits.push(chars[i]);
                    }
                    bump!();
                }
            }
            if i < chars.len() && chars[i] == 'i' && !chars.get(i + 1).is_some_and(|d| d.is_alphanumeric() || *d == '_' || *d == '〇') {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED_TYPE",
                    "imaginary literals are not supported by the browser compiler yet",
                ));
            }
            if i < chars.len() && (chars[i].is_alphabetic() || chars[i] == '_' || chars[i] == '〇') {
                return Err(Diagnostic::new(pos, "E_INTEGER_LITERAL", "malformed integer literal"));
            }
            if floating {
                // Rust and Java both parse decimal text with correct rounding.
                let v: f64 = digits
                    .parse()
                    .map_err(|_| Diagnostic::new(pos, "E_FLOAT_LITERAL", "malformed float literal"))?;
                out.push(Token {
                    tok: Tok::Float(v.to_bits()),
                    pos,
                });
                continue;
            }
            let value = digits.parse::<u64>().ok().filter(|v| *v <= 1u64 << 63);
            if value.is_none() {
                return Err(Diagnostic::new(
                    pos,
                    "E_INTEGER_RANGE",
                    "integer literal does not fit in a signed 64-bit int",
                ));
            }
            let v = value.unwrap();
            out.push(Token {
                tok: Tok::Int(if v == 1u64 << 63 { None } else { Some(v) }),
                pos,
            });
            continue;
        }
        if c == '"' || c == '\'' {
            let quote = c;
            bump!();
            let mut s = String::new();
            loop {
                if i >= chars.len() || chars[i] == '\n' {
                    return Err(Diagnostic::new(pos, "E_STRING", "unterminated string literal"));
                }
                let ch = chars[i];
                if ch == quote {
                    bump!();
                    break;
                }
                if ch == '\\' {
                    bump!();
                    if i >= chars.len() {
                        return Err(Diagnostic::new(pos, "E_STRING", "unterminated string literal"));
                    }
                    let e = chars[i];
                    match e {
                        'n' => s.push('\n'),
                        'r' => s.push('\r'),
                        't' => s.push('\t'),
                        '"' => s.push('"'),
                        '\'' => s.push('\''),
                        '\\' => s.push('\\'),
                        'u' if chars.get(i + 1) == Some(&'{') => {
                            bump!();
                            bump!();
                            let mut hex = String::new();
                            while i < chars.len() && chars[i] != '}' && hex.len() <= 6 {
                                hex.push(chars[i]);
                                bump!();
                            }
                            if i >= chars.len() || chars[i] != '}' {
                                return Err(Diagnostic::new(pos, "E_STRING", "malformed \\u{...} escape"));
                            }
                            let cp = u32::from_str_radix(&hex, 16).ok().and_then(char::from_u32);
                            match cp {
                                Some(cp) => s.push(cp),
                                None => return Err(Diagnostic::new(pos, "E_STRING", "invalid Unicode scalar in \\u{...} escape")),
                            }
                        }
                        other => s.push(other), // spec 16: unknown escape keeps the character
                    }
                    bump!();
                    continue;
                }
                s.push(ch);
                bump!();
                if s.len() > MAX_STRING_BYTES {
                    return Err(Diagnostic::new(pos, "E_SOURCE_LIMIT", "string literal is too long"));
                }
            }
            out.push(Token { tok: Tok::Str(s), pos });
            continue;
        }
        let next = chars.get(i + 1).copied();
        let (tok, len) = match (c, next) {
            ('(', _) => (Tok::LParen, 1),
            (')', _) => (Tok::RParen, 1),
            ('{', _) => (Tok::LBrace, 1),
            ('}', _) => (Tok::RBrace, 1),
            ('[', _) => (Tok::LBracket, 1),
            (']', _) => (Tok::RBracket, 1),
            (';', _) => (Tok::Semi, 1),
            (',', _) => (Tok::Comma, 1),
            (':', Some(':')) => (Tok::ColonColon, 2),
            (':', _) => (Tok::Colon, 1),
            ('•', _) => (Tok::Bullet, 1),
            ('-', Some('>')) => (Tok::Arrow, 2),
            ('-', Some('-')) => (Tok::MinusMinus, 2),
            ('-', _) => (Tok::Minus, 1),
            ('+', Some('+')) => (Tok::PlusPlus, 2),
            ('+', Some('=')) => (Tok::PlusAssign, 2),
            ('+', _) => (Tok::Plus, 1),
            ('.', _) => (Tok::Dot, 1),
            ('=', Some('=')) => (Tok::EqEq, 2),
            ('=', _) => (Tok::Assign, 1),
            ('!', Some('=')) => (Tok::NotEq, 2),
            ('!', _) => (Tok::Bang, 1),
            ('¬', _) => (Tok::UnicodeNot, 1),
            ('<', Some('=')) => (Tok::Le, 2),
            ('<', _) => (Tok::Lt, 1),
            ('>', Some('=')) => (Tok::Ge, 2),
            ('>', _) => (Tok::Gt, 1),
            ('*', _) => (Tok::Star, 1),
            ('/', _) => (Tok::Slash, 1),
            ('%', _) => {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED",
                    "removed arithmetic operator is not part of AttoLang",
                ));
            }
            ('?', _) => (Tok::Question, 1),
            ('|', Some('>')) => (Tok::PipeGt, 2),
            ('|', _) => (Tok::Pipe, 1),
            ('&', _) => (Tok::Amp, 1),
            ('^', _) => (Tok::Caret, 1),
            ('@', _) => (Tok::At, 1),
            ('`', _) => {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED",
                    "template strings are not supported by the browser compiler yet",
                ))
            }
            ('#', _) => {
                return Err(Diagnostic::new(
                    pos,
                    "E_UNSUPPORTED",
                    "Symbols are not supported by the browser compiler yet",
                ))
            }
            _ => return Err(Diagnostic::new(pos, "E_TOKEN", "unexpected character")),
        };
        for _ in 0..len {
            bump!();
        }
        out.push(Token { tok, pos });
    }
    out.push(Token {
        tok: Tok::Eof,
        pos: Pos { line, col },
    });
    Ok(out)
}

#[cfg(test)]
mod bang_exception_keyword_tests {
    use super::*;

    #[test]
    fn canonical_exception_bang_lexical_boundaries() {
        // Mirrors atto-spec PR #146; this checks lexer identity, never
        // compiled Error/Result guest execution or actor supervision.
        let cases: &[(&str, &str)] = &[
            ("trap! parse_id(\"42\")", "trap!"),
            ("throw! Error(\"bad\")", "throw!"),
            ("raise! Error(\"bad\")", "raise!"),
            ("panic! Error(\"bad\")", "panic!"),
            ("trap parse_id(\"42\")", ""),
            ("throw Error(\"bad\")", ""),
            ("raise Error(\"bad\")", ""),
            ("panic Error(\"bad\")", ""),
            ("trap !ready", ""),
            ("trap!=next", ""),
            ("trap!eq next", ""),
            ("trapped! parse_id()", ""),
            ("copy! owned", ""),
            ("\"trap! throw! raise! panic!\"", ""),
            ("// trap! throw! raise! panic!\n42", ""),
            ("/* trap! throw! raise! panic! */ 42", ""),
        ];
        assert_eq!(cases.len(), 16);
        for (source, expected) in cases {
            let tokens = lex(source).unwrap();
            let got: Vec<&str> = tokens.iter().filter_map(|t| match &t.tok {
                Tok::Ident(s) if matches!(s.as_str(), "trap!" | "throw!" | "raise!" | "panic!") =>
                    Some(s.as_str()),
                _ => None,
            }).collect();
            let want: Vec<&str> = if expected.is_empty() { vec![] } else { vec![expected] };
            assert_eq!(got, want, "lexical exception-bang mismatch in {source:?}");
        }
    }

    #[test]
    fn contiguous_keywords_are_single_tokens_without_comparison_collisions() {
        let tokens = lex("trap! f(); throw! err; raise! err; panic! err").unwrap();
        let names: Vec<&str> = tokens.iter().filter_map(|t| match &t.tok {
            Tok::Ident(s) => Some(s.as_str()), _ => None,
        }).collect();
        assert_eq!(names, vec!["trap!", "f", "throw!", "err", "raise!", "err", "panic!", "err"]);

        let separate = lex("trap !f; trap!eq throw!= other_trap!").unwrap();
        assert!(matches!(&separate[0].tok, Tok::Ident(s) if s == "trap"));
        assert_eq!(separate[1].tok, Tok::Bang);
        assert!(matches!(&separate[4].tok, Tok::Ident(s) if s == "trap"));
        assert_eq!(separate[5].tok, Tok::Bang);
        assert!(matches!(&separate[6].tok, Tok::Ident(s) if s == "eq"));
        assert!(matches!(&separate[7].tok, Tok::Ident(s) if s == "throw"));
        assert_eq!(separate[8].tok, Tok::NotEq);
        assert!(matches!(&separate[9].tok, Tok::Ident(s) if s == "other_trap"));
        assert_eq!(separate[10].tok, Tok::Bang);
    }
}

#[cfg(test)]
mod line_ending_parity_tests {
    use super::*;

    #[test]
    fn line_comment_and_positions_match_across_endings() {
        for newline in ["\n", "\r", "\r\n"] {
            let source = format!("// fake /*{newline}  next");
            let tokens = lex(&source).unwrap();
            assert_eq!(tokens[0].tok, Tok::Ident("next".into()), "{source:?}");
            assert_eq!(tokens[0].pos, Pos { line: 2, col: 3 });
            assert_eq!(tokens[1].tok, Tok::Eof);
            let block = format!("/*{newline}*/ next");
            assert_eq!(lex(&block).unwrap()[0].pos, Pos { line: 2, col: 4 });
            let bad = format!("// fake /*{newline}  // \u{202e}");
            let err = lex(&bad).unwrap_err();
            assert_eq!(err.code, "E_SOURCE_BIDI");
            assert_eq!(err.pos, Pos { line: 2, col: 6 });
        }
        let tokens = lex("a\r\nb\r\rc\n d").unwrap();
        let positions: Vec<_> = tokens[..4].iter().map(|t| t.pos).collect();
        assert_eq!(positions, vec![
            Pos { line: 1, col: 1 }, Pos { line: 2, col: 1 },
            Pos { line: 4, col: 1 }, Pos { line: 5, col: 2 },
        ]);
    }

    #[test]
    fn compiler_emits_same_wasm_for_line_comment_endings() {
        let baseline = crate::compile("pub fnc main(): int { return 42; }").unwrap();
        assert!(baseline.starts_with(b"\0asm"));
        for newline in ["\n", "\r", "\r\n"] {
            let source = format!("// fake /*{newline}pub fnc main(): int {{ return 42; }}");
            assert_eq!(crate::compile(&source).unwrap(), baseline, "{source:?}");
        }
    }
}

#[cfg(test)]
#[test]
fn mandatory_bang_keyword_separator_rejects_compact_forms() {
    for keyword in ["trap!", "throw!", "raise!", "panic!", "copy!", "copy!!",
        "take!", "move!", "borrow!", "share!", "pin!", "drop!", "pipe!", "rpipe!", "stop!", "expand!"] {
        for tail in ["value", "(42)", "/*comment*/ value", "", "\u{a0}value"] {
            let source = format!("{keyword}{tail}");
            let error = lex(&source).unwrap_err();
            assert_eq!(error.code, "E_BANG_KEYWORD_WHITESPACE", "{source}: {error}");
        }
        for gap in [" ", "\t", "\n", "\r\n", "\u{b}", "\u{c}"] {
            assert!(lex(&format!("{keyword}{gap}value")).is_ok(), "{keyword} {gap:?}");
        }
    }
}

#[cfg(test)]
mod lexical_refinement_tests {
    use super::*;
    fn oracle(prefix: &str) -> Pos {
        let normalized = prefix.replace("\r\n", "\n").replace('\r', "\n");
        Pos {
            line: normalized.chars().filter(|&c| c == '\n').count() as u32 + 1,
            col: normalized.rsplit('\n').next().unwrap().chars().count() as u32 + 1,
        }
    }

    #[test]
    fn production_positions_refine_normalized_prefixes() {
        let alphabet = ['x', ' ', '\r', '\n', 'π', '🚀'];
        let mut cases = 0usize;
        let mut boundaries = 0usize;
        for len in 0..=6u32 {
            for mut code in 0..alphabet.len().pow(len) {
                let mut source = String::new();
                let (mut line, mut col, mut prior) = (1u32, 1u32, false);
                assert_eq!(Pos { line, col }, oracle(&source));
                boundaries += 1;
                for _ in 0..len {
                    let c = alphabet[code % alphabet.len()];
                    code /= alphabet.len();
                    source.push(c);
                    advance_source_position(c, &mut prior, &mut line, &mut col);
                    assert_eq!(Pos { line, col }, oracle(&source), "{source:?}");
                    boundaries += 1;
                }
                let prefix = format!("/*{source}*/ ");
                let tokens = lex(&format!("{prefix}next")).unwrap();
                assert_eq!(tokens[0].tok, Tok::Ident("next".into()));
                assert_eq!(tokens[0].pos, oracle(&prefix));
                assert_eq!(tokens[1].tok, Tok::Eof);
                let raw = format!("/*{source}");
                let error = lex(&format!("{raw}\u{202e}")).unwrap_err();
                assert_eq!(error.code, "E_SOURCE_BIDI");
                assert_eq!(error.pos, oracle(&raw));
                cases += 1;
            }
        }
        assert_eq!(cases, 55_987);
        assert_eq!(boundaries, 380_713);
        println!("LLVM_LEXICAL_REFINEMENT cases={cases} boundaries={boundaries}");
    }
}

#[cfg(test)]
mod removed_rt_fail_v1_tests {
    use super::*;
    #[test]
    fn rejects_removed_operation_across_trivia_and_unreachable_source() {
        for source in ["rt fail", "rt\tfail", "rt\nfail", "rt /* outer /* nested */ */ fail",
                       "rt // comment\n fail", "return 42; rt fail"] {
            let diagnostic = lex(source).expect_err(source);
            assert_eq!(diagnostic.code, "E_REMOVED_RT_FAIL", "{source}");
        }
    }
    #[test]
    fn preserves_comments_literals_identifiers_and_punctuation() {
        for source in ["// rt fail\n42", "/* rt fail /* nested */ */ 42", "\"rt fail\"",
                       "rt_failure", "fail", "rt + fail", "rt /* fail */ other"] {
            assert!(lex(source).is_ok(), "{source}");
        }
    }
}
