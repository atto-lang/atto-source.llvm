use atto_compiler::compile;
use std::io::Write;
use std::process::{Command, Stdio};

#[test]
fn scalar_negative_aliases_emit_identical_guest_and_execute() {
    for kind in ["fnc", "routine"] {
        let plain = compile(&format!("pub {kind} main(): int {{ return 42; }}")).unwrap();
        for marker in ["nos", "nosusp"] {
            let source = format!("pub {marker} {kind} main(): int {{ return 42; }}");
            let bytes = compile(&source).unwrap_or_else(|e| panic!("{source}: {e}"));
            assert_eq!(bytes, plain);
            let mut child = Command::new("node").arg("-e").arg(
                "const fs=require('node:fs'); const m=new WebAssembly.Module(fs.readFileSync(0)); const g=new WebAssembly.Instance(m,{}); if(g.exports.main()!==42n)process.exit(1);"
            ).stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped())
             .spawn().expect("Node required for guest execution");
            child.stdin.take().unwrap().write_all(&bytes).unwrap();
            let out=child.wait_with_output().unwrap();
            assert!(out.status.success(), "{}", String::from_utf8_lossy(&out.stderr));
        }
    }
}

#[test]
fn all_conflicting_and_duplicate_negative_color_pairs_reject() {
    for a in ["nos", "nosusp", "susp", "suspends", "async", "⧖", "∂"] {
        for b in ["nos", "nosusp", "susp", "suspends", "async", "⧖", "∂"] {
            if !matches!(a,"nos"|"nosusp") && !matches!(b,"nos"|"nosusp") { continue; }
            let source=format!("pub {a} {b} fnc main(): int {{ return 42; }}");
            assert_eq!(compile(&source).unwrap_err().code,"E_DUPLICATE_EFFECT","{source}");
        }
    }
}

#[test]
fn negative_aliases_do_not_admit_await_or_reserve_names() {
    for marker in ["nos","nosusp"] {
        let source=format!("pub {marker} fnc main(): int {{ return await 42; }}");
        assert!(compile(&source).is_err());
    }
    let source="pub fnc main(): int { val int nos = 20; val int nosusp = 22; return nos + nosusp; }";
    assert!(compile(source).is_ok());
}
