use atto_compiler::compile;

#[test]
fn braced_return_match_requires_a_value_before_lowering() {
    for (arm, why) in [
        ("{}", "empty"),
        ("{ 7; }", "fallthrough"),
        ("{ return; }", "void"),
        ("{ do if flag then return 7; fi }", "partial conditional"),
        ("{ do if flag then return 7; else 8; fi }", "fallthrough else branch"),
        ("{ do if flag then 7; else return 8; fi }", "fallthrough then branch"),
        ("{ if flag { return 7; } }", "partial conditional"),
        ("{ if flag { return 7; } else { 8; } }", "fallthrough else branch"),
        ("{ if flag { 7; } else { return 8; } }", "fallthrough then branch"),
    ] {
        let source = format!(
            "pub fnc main(): int {{ let bool flag = true; return match 1 over on 1 -> {arm} on _ -> {{ return 8; }} end; return 99; }}"
        );
        let error = compile(&source).expect_err(why);
        assert!(error.render().contains("braced return match arm must produce a value"),
                "{why}: {}", error.render());
    }
}

#[test]
fn admitted_return_match_and_procedural_match_remain_distinct() {
    for source in [
        "pub fnc main(): int { return match 1 over on 1 -> { return 7; } on _ -> { return 8; } end; }",
        "pub fnc main(): int { return match 1 over on 1 -> 7, on _ -> 8 end; }",
        "pub fnc main(): int { do match 1 over on 1 -> { } on _ -> { } end return 42; }",
        "pub fnc main(): int { do match 1 over on 1 -> { return 7; } on _ -> { return 8; } end }",
    ] {
        let wasm = compile(source).unwrap_or_else(|e| panic!("{}: {}", source, e.render()));
        assert!(wasm.starts_with(b"\0asm"));
    }
}

#[test]
fn return_match_cannot_break_past_the_selected_result() {
    let source = "pub fnc main(): int { loop { return match 1 over on 1 -> { break; return 7; } on _ -> { return 8; } end; } return 99; }";
    let error = compile(source).expect_err("earlier loop transfer bypasses arm result");
    assert!(error.render().contains("braced return match arm must produce a value"),
            "{}", error.render());
}
