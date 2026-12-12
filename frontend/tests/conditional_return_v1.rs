use atto_compiler::compile;
use std::{io::Write,process::{Command,Stdio}};
fn guest(source:&str,expected:i64){
    let wasm=compile(source).unwrap_or_else(|e|panic!("{source}: {e}"));
    let script="const fs=require('node:fs');const a=require('node:assert/strict');(async()=>{const b=fs.readFileSync(0);a.ok(WebAssembly.validate(b));const m=new WebAssembly.Module(b);const {exports:e}=new WebAssembly.Instance(m,{atto:{}});a.equal(e.main(),BigInt(process.argv[1]));if(e.panic_code)a.equal(e.panic_code.value,0);})().catch(e=>{console.error(e);process.exitCode=1;});";
    let mut child=Command::new("node").args(["-e",script,"--",&expected.to_string()]).stdin(Stdio::piped()).stdout(Stdio::piped()).stderr(Stdio::piped()).spawn().expect("Node required");
    child.stdin.take().unwrap().write_all(&wasm).unwrap();
    let out=child.wait_with_output().unwrap();
    assert!(out.status.success(),"{source}: {}",String::from_utf8_lossy(&out.stderr));
    assert!(out.stdout.is_empty());
}
#[test]
fn scalar_and_ternary_guest(){
    for (body,expected) in [
        ("return true ? 42 : 7;",42),
        ("return? true ? 42 : 0; return 7;",42),
        ("^? false ? 99 : 0; return 42;",42),
        ("return?=[42,99] true ? 42 : 0; return 7;",42),
        ("^?=0 false ? 42 : 0; return 7;",0),
        ("^? true?42:0; return 7;",42),
        ("^?/* comment */ true ? 42 : 0; return 7;",42),
        ("return? false ? 9 : true ? 42 : 0; return 7;",42),
        ("return?=[1,42] false ? 42 : 7; return 42;",42),
        ("return true ? 0 : 42;",0),
        ("^? 0; ^? -42; return 7;",-42),
        ("^?=[-9223372036854775808,42] -9223372036854775808; return 1;",i64::MIN),
    ] { guest(&format!("pub fnc main(): int {{ {body} }}"),expected); }
}
#[test]
fn typed_carrier_payload_is_not_truthiness(){
    guest("fnc choose(): Option<int> { return Some(0); } pub fnc main(): int { ^? choose(); return 42; }",0);
    guest("fnc choose(): Option<int> { return None; } pub fnc main(): int { ^? choose(); return 42; }",42);
    guest("fnc choose(): Result<int,string> { return Ok(0); } pub fnc main(): int { return? choose(); return 42; }",0);
    guest("fnc choose(): Result<int,string> { return Err(\"no\"); } pub fnc main(): int { return? choose(); return 42; }",42);
    guest("fnc choose(): bool { return? false; ^? true; return false; } pub fnc main(): int { return choose() ? 42 : 0; }",42);
}
#[test]
fn syntax_and_type_denials(){
    for body in [
        "return /* gap */ ? true ? 42 : 0; return 1;",
        "^/* gap */? true ? 42 : 0; return 1;",
        "return\n? true ? 42 : 0; return 1;",
        "^\t? true ? 42 : 0; return 1;",
        "return? /* gap */ =42 42; return 1;",
        "^?/* gap */=42 42; return 1;",
        "^? true ? 42; return 1;",
        "return? true ? 42 : false; return 1;",
        "val x = return? 42; return x;",
        "^?= [1,true] true ? 42 : 0; return 1;",
        "^?=[] 42; return 1;",
        "^?=[42,42] 42; return 1;",
        "^? 0;",
    ] { let src=format!("pub fnc main(): int {{ {body} }}"); assert!(compile(&src).is_err(),"{src}"); }
}

#[test]
fn ordinary_guarded_scalar_match_binding_is_initialized_before_test(){
    guest("pub fnc main(): int { val x=42; do match x over on n when n eq 42 -> { return n; } on _ -> { return 7; } end return 0; }",42);
}
