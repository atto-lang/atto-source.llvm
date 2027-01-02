//! Executable bounded Rust-hosted LLVM-repository frontend compiler gate.
//! This compiles real .atto into a Wasm module; it does NOT prove native
//! LLVM/C++ AOT, actor mailbox delivery, or authenticated supervisor CONTROL.
use atto_compiler::compile;
use atto_compiler::{ast::{Type, ActorSendEffect}, check, lexer, parser::Parser};

#[test]
fn receives_header_survives_ast_and_checker_revalidates_mutated_metadata() {
    let mut parser = Parser::new(lexer::lex(ACTOR).expect("lex valid actor"));
    let parsed = parser.parse_program().expect("parse valid actor");
    assert_eq!(parsed.actors.len(), 1);
    assert_eq!(parsed.actors[0].receives, Some(Type::Int));
    assert_eq!(parsed.actors[0].sends, None);

    let mut corrupted = parsed.clone();
    corrupted.actors[0].receives = Some(Type::Bool);
    match check::check(&corrupted) {
        Err(err) => assert_eq!(err.code, "E_ACTOR_RECEIVES"),
        Ok(_) => panic!("changed AST receives metadata must fail closed"),
    }

    corrupted = parsed.clone();
    corrupted.actors[0].receive = None;
    match check::check(&corrupted) {
        Err(err) => assert_eq!(err.code, "E_ACTOR_RECEIVES"),
        Ok(_) => panic!("removed receive handler must not satisfy original AST contract"),
    }

    let legacy = ACTOR.replace("Worker receives int as", "Worker as");
    let mut parser = Parser::new(lexer::lex(&legacy).expect("lex legacy actor"));
    let legacy = parser.parse_program().expect("parse legacy actor");
    assert_eq!(legacy.actors[0].receives, None);
}


const ACTOR: &str = "define actor Worker receives int as
    receive(ActorMail<int> mail): void { return; }
end
pub fnc main(): int { return 0; }";

#[test]
fn canonical_typed_int_header_compiles_real_wasm_artifact() {
    let wasm = compile(ACTOR).expect("matching ActorMail<int> header must compile");
    assert!(wasm.len() > 8, "no compiler artifact emitted");
    assert_eq!(&wasm[..4], b"\0asm", "compiler did not emit WebAssembly");
    let legacy = ACTOR.replace("Worker receives int as", "Worker as");
    let old = compile(&legacy).expect("legacy header must remain supported");
    assert!(old.len() > 8);
    assert_eq!(&old[..4], b"\0asm");
}

#[test]
fn typed_headers_must_agree_with_exact_concrete_mailbox() {
    let mismatch = ACTOR.replace("receives int as", "receives bool as");
    assert_eq!(compile(&mismatch).unwrap_err().code, "E_ACTOR_RECEIVES");
    let no_handler = ACTOR.replace(
        "receive(ActorMail<int> mail): void { return; }", "");
    assert_eq!(compile(&no_handler).unwrap_err().code, "E_ACTOR_RECEIVES");
    let wrong_handler = ACTOR.replace("ActorMail<int>", "ActorMail<bool>");
    assert_eq!(compile(&wrong_handler).unwrap_err().code, "E_ACTOR_RECEIVES");
}

#[test]
fn checked_outbound_effect_header_and_inert_susp_compile_to_real_wasm() {
    let typed = ACTOR
        .replace("receives int as", "receives int sends int as")
        .replace("receive(ActorMail<int>", "susp receive(ActorMail<int>")
        .replace("pub fnc main()", "pub susp fnc main()");
    let compiled = compile(&typed).expect("a checked scalar actor contract must compile");
    assert!(compiled.starts_with(b"\0asm"), "the compiler must emit real Wasm");
    // Legacy actors may omit receives while still explicitly bounding sends.
    let legacy_inbox = ACTOR.replace("receives int as", "sends int as");
    assert!(compile(&legacy_inbox).is_ok());
}

#[test]
fn unsupported_actor_contracts_fail_closed_before_wasm() {
    for source in [
        ACTOR.replace("receives int as", "receives never as"),
        ACTOR.replace("receives int as", "receives int emits int as"),
    ] {
        assert_eq!(compile(&source).unwrap_err().code, "E_UNSUPPORTED");
    }
    assert_eq!(compile(&ACTOR.replace("receives int as", "receives int sends void as"))
        .unwrap_err().code, "E_ACTOR_SEND_CONTRACT");
    assert_eq!(compile(&ACTOR.replace("receives int as", "receives int sends bool sends int as"))
        .unwrap_err().code, "E_ACTOR_CONTRACT");
    let string_mail = ACTOR
        .replace("receives int as", "receives string sends int as")
        .replace("ActorMail<int>", "ActorMail<string>");
    assert_eq!(compile(&string_mail).unwrap_err().code, "E_UNSUPPORTED_TYPE");
    // Neither duplicate clauses nor erased unions can widen the ingress.
    assert!(compile(&ACTOR.replace("receives int as", "receives int receives int as")).is_err());
    assert!(compile(&ACTOR.replace("receives int as", "receives int | bool as")).is_err());
}


#[test]
fn sends_never_is_an_explicit_empty_actor_data_effect() {
    let source = ACTOR.replace("receives int as", "receives int sends never as");
    let wasm = compile(&source).expect("empty outbound effect must compile");
    assert!(wasm.starts_with(b"\0asm"));
    let mut parser = Parser::new(lexer::lex(&source).unwrap());
    let ast = parser.parse_program().unwrap();
    assert_eq!(ast.actors[0].sends, Some(ActorSendEffect::Never),
        "never is a distinct actor effect, not Type::Void");
    let legacy = ACTOR.replace("receives int as", "sends never as");
    assert!(compile(&legacy).unwrap().starts_with(b"\0asm"));
}

#[test]
fn sends_void_and_duplicate_empty_effects_are_not_accepted() {
    assert_eq!(compile(&ACTOR.replace("receives int as", "receives int sends void as"))
        .unwrap_err().code, "E_ACTOR_SEND_CONTRACT");
    for header in [
        "receives int sends never sends int",
        "receives int sends int sends never",
        "sends never receives int",
    ] {
        assert!(compile(&ACTOR.replace("receives int", header)).is_err());
    }
}

#[test]
fn canonical_bool_never_fixture_compiles_to_wasm() {
    let source = include_str!("fixtures/actor-bool-never-parity-v1.atto");
    let wasm = compile(source).expect("bool inbox and empty outbound effect must compile");
    assert!(wasm.starts_with(b"\0asm"));
}

#[test]
fn forged_void_payload_effect_does_not_bypass_parser_rejection() {
    let mut parser = Parser::new(lexer::lex(ACTOR).unwrap());
    let mut program = parser.parse_program().unwrap();
    program.actors[0].sends = Some(ActorSendEffect::Payload(Type::Void));
    assert_eq!(check::check(&program).unwrap_err().code, "E_ACTOR_SEND_CONTRACT");
}

#[test]
fn suspension_aliases_share_the_existing_bounded_scalar_profile() {
    let mut canonical = None;
    for spelling in ["suspends", "susp", "async", "⧖", "∂"] {
        let source = ACTOR
            .replace("receive(ActorMail<int>", &format!("{spelling} receive(ActorMail<int>"))
            .replace("pub fnc main()", &format!("pub {spelling} fnc main()"));
        let compiled = compile(&source).expect("bounded non-suspending profile");
        assert!(compiled.starts_with(b"\0asm"));
        if let Some(ref expected) = canonical {
            assert_eq!(&compiled, expected, "{spelling}");
        } else {
            canonical = Some(compiled);
        }
        let unsupported = format!("pub {spelling} fnc main(): int {{ return await 42; }}");
        assert!(compile(&unsupported).is_err(), "{spelling}");
        let identifier = format!("pub fnc main(): int {{ val int {spelling} = 1; return 0; }}");
        assert!(compile(&identifier).is_err(), "{spelling}");
    }
}

#[test]
fn canonical_bool_actor_negative_fixtures_do_not_emit_wasm() {
    for (source, expected) in [
        (include_str!("fixtures/typed-actor-bool-v1/02-receives-handler-mismatch.atto"), "E_ACTOR_RECEIVES"),
        (include_str!("fixtures/typed-actor-bool-v1/03-sends-void-invalid.atto"), "E_ACTOR_SEND_CONTRACT"),
        (include_str!("fixtures/typed-actor-bool-v1/04-duplicate-sends-clause.atto"), "E_ACTOR_CONTRACT"),
    ] {
        let error = compile(source).expect_err("canonical negative must not emit Wasm");
        assert_eq!(error.code, expected);
    }
}

#[test]
fn nominal_actor_inbox_does_not_fall_back_to_scalar_mail() {
    // Same closed local nominal receiver shape as the JS compiler profile.
    // This frontend is still scalar-only; neither known tags nor a host
    // codec qualify nominal transport. No artifact may be emitted.
    let source = "define enum Work as Ready = 1 Run: int = 2 end\n\
define actor Worker receives Work sends never as\n\
receive(ActorMail<Work> mail): void {\n\
match mail.value over\n\
on Work.Ready -> { stdio.println(-7); }\n\
on Work.Run(number) -> { stdio.println(number); }\n\
end return; } end\n\
pub fnc main(): int { val worker = spawn Worker(); return 0; }";
    for candidate in [
        source.to_owned(),
        source.replace("receives Work", "receives int"),
        source.replace("ActorMail<Work>", "ActorMail<int>"),
        source.replace("Run: int = 2", "Run: int = 1"),
        source.replace("on Work.Run(number)", "on Other.Run(number)"),
        source.replace("on Work.Run(number) -> { stdio.println(number); }", ""),
    ] {
        assert!(compile(&candidate).is_err(), "unlowered nominal mailbox emitted Wasm");
    }
    let positive = "define actor Worker receives int sends never as receive(ActorMail<int> mail): void { return; } end\npub fnc main(): int { val worker = spawn Worker(); worker.send(42); return 0; }";
    assert!(compile(positive).unwrap().starts_with(b"\0asm"), "scalar positive control");
}
