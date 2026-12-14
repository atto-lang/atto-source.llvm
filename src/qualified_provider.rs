//! Explicit closed zero-argument provider IR for trusted package orchestration.
//! Not native package discovery or an authenticated ABI manifest.
use std::fmt::Write as _;
fn ident(s: &str) -> bool {
    !s.is_empty() && s.len() <= 128 && s.bytes().enumerate().all(|(i,c)|
        c.is_ascii_alphabetic() || c == b'_' || (i > 0 && c.is_ascii_digit()))
}
fn deny(s: &str) -> String { format!("E_QUALIFIED_PROVIDER: {s}") }
pub(crate) fn export_name(package: &str, version: &str, namespace: &str, symbol: &str) -> Result<String,String> {
    if !ident(package) || !ident(namespace) || !ident(symbol) || symbol == "main"
        || version.is_empty() || version.len() > 64
        || !version.bytes().all(|c| c.is_ascii_alphanumeric() || b".-+".contains(&c)) {
        return Err(deny("invalid identity"));
    }
    let mut result=String::from("atto_pkg_v1");
    for field in [package,version,namespace,symbol] {
        result.push('_');
        for b in field.bytes(){write!(&mut result,"{b:02x}").map_err(|e|e.to_string())?;}
    }
    // Different from Cranelift's status/output ABI. This returns i64 and
    // retains native checked trap behavior. Never bind as _i64a0.
    result.push_str("_llvm_i64ret0");
    Ok(result)
}
pub(crate) fn portable_name(package:&str,version:&str,namespace:&str,symbol:&str)->Result<String,String>{
    let name=export_name(package,version,namespace,symbol)?;
    Ok(format!("{}_portable_i64a0",name.strip_suffix("_llvm_i64ret0").ok_or_else(||deny("ABI suffix"))?))
}
pub(crate) fn compile(input: &str, package: &str, version: &str, namespace: &str, symbol: &str) -> Result<String,String>{
    let export=export_name(package,version,namespace,symbol)?;
    let source=selected_source(input,namespace,symbol)?;
    super::compile_ir_impl_export(&source,super::LibraryProfile::FreestandingCore,None,None,Some(&export))
}
pub(crate) fn compile_portable(input:&str,package:&str,version:&str,namespace:&str,symbol:&str)->Result<String,String>{
    let export=portable_name(package,version,namespace,symbol)?;
    let source=selected_source(input,namespace,symbol)?;
    super::qualified_consumer::compile_portable_provider(&source,&export)
}
fn selected_source(input:&str,namespace:&str,symbol:&str)->Result<String,String>{
    let source=admit(input,namespace,symbol)?;
    super::compile_ir_impl_export(&source,super::LibraryProfile::FreestandingCore,None,None,Some(&export))
}
fn admit(input:&str,namespace:&str,symbol:&str)->Result<String,String>{
    if input.len()>4096 || input.contains('\0'){return Err(deny("source budget"));}
    let header=format!("namespace {namespace};\npub fnc {symbol}(): int {{ return ");
    let expr=input.strip_prefix(&header).and_then(|s|s.strip_suffix("; }\n"))
        .ok_or_else(||deny("exact public zero-argument provider required"))?;
    // No identifiers, comments, braces, strings, calls or injected statements.
    // Full ordinary checked scalar compiler validates the admitted expression.
    if expr.is_empty() || expr.len()>1024 || !expr.bytes().all(|b|b.is_ascii_digit() || b" +-*/()".contains(&b))
        || expr.contains("//") || expr.contains("/*") || expr.contains("*/") {
        return Err(deny("closed integer expression required"));
    }
    Ok(format!("pub fnc main(): int {{ return {expr}; }}\n"))
    Ok(format!("pub fnc main(): int {{ return {expr}; }}"))
}
/// Explicit shared status/out ABI, zero-argument closed scalar profile only.
/// Same checked arithmetic emitter; failure branches return instead of trap.
/// Caller must provide a valid aligned writable i64 output pointer.
pub(crate) fn compile_portable(input:&str, package:&str, version:&str, namespace:&str, symbol:&str)->Result<String,String>{
    use super::{Type,TExpr,TStmt,TE,BinOp,FunctionEmitter};
    let legacy=export_name(package,version,namespace,symbol)?;
    let name=legacy.strip_suffix("_llvm_i64ret0").ok_or_else(||deny("ABI suffix"))?.to_owned()+"_portable_i64a0";
    let source=admit(input,namespace,symbol)?;
    let tokens=atto_compiler::lexer::lex(&source).map_err(|e|e.to_string())?;
    super::admit_freestanding_tokens(&tokens)?;
    let program=atto_compiler::parser::Parser::new(tokens).parse_program().map_err(|e|e.to_string())?;
    let typed=super::check::check_native_portable_provider_candidate(&program).map_err(|e|e.to_string())?;
    if typed.funcs.len()!=1||typed.main!=0||!typed.imports.is_empty()||typed.heap||typed.strings||typed.guest_eh
      ||!typed.actors.is_empty()||!typed.globals.is_empty()||!typed.generators.is_empty()||!typed.data.is_empty(){
        return Err(deny("unexpected typed program"));
    }
    let f=&typed.funcs[0];
    if f.name!="main"||f.ret!=Type::Int||!f.params.is_empty()||!f.locals.is_empty(){return Err(deny("unexpected entry ABI"));}
    let [TStmt::Return(Some(e))]=f.body.as_slice() else{return Err(deny("closed return"));};
    fn closed(e:&TE, depth:usize, budget:&mut usize)->bool{
        *budget+=1;
        if depth>32||*budget>256||e.ty!=Type::Int{return false;}
        match &e.e{
            TExpr::I64(_)=>true,
            TExpr::Neg(x)=>closed(x,depth+1,budget),
            TExpr::Bin(BinOp::Add|BinOp::Sub|BinOp::Mul|BinOp::Div,a,b)=>closed(a,depth+1,budget)&&closed(b,depth+1,budget),
            _=>false
        }
    }
    if !closed(e,0,&mut 0){return Err(deny("closed integer expression required"));}
    let names=vec![name];
    let mut emitter=FunctionEmitter::new(&typed,f)?;
    emitter.stable_symbols=Some(&names);
    emitter.portable_provider=true;
    let (body,calls)=emitter.emit_with_callees(0)?;
    if !calls.is_empty()||body.contains("@llvm.trap")||body.contains("unreachable"){return Err(deny("unexpected emitted effect"));}
    Ok(format!("declare {{ i64, i1 }} @llvm.sadd.with.overflow.i64(i64, i64)\ndeclare {{ i64, i1 }} @llvm.ssub.with.overflow.i64(i64, i64)\ndeclare {{ i64, i1 }} @llvm.smul.with.overflow.i64(i64, i64)\n{body}"))
}
#[cfg(test)]
mod tests{
    use super::*;
    #[test]
    fn portable_provider_checked_ir(){
        let src="namespace billing;\npub fnc value(): int { return (42+1)/0; }\n";
        let ir=compile_portable(src,"pkg","1.0.0","billing","value").unwrap();
        assert!(ir.contains("_portable_i64a0(i64 %unused0"));
        assert!(ir.contains("ret i32 1")&&ir.contains("select i1")&&ir.contains("store i64"));
        assert!(!ir.contains("@llvm.trap")&&!ir.contains("unreachable"));
        let tokens=atto_compiler::lexer::lex("pub fnc main(): int { return 1/0; }").unwrap();
        let ordinary=atto_compiler::parser::Parser::new(tokens).parse_program().unwrap();
        assert!(super::super::check::check(&ordinary).is_err());
        let tokens=atto_compiler::lexer::lex("pub fnc main(): int { return 42; } pub fnc x(): int { return 0; }").unwrap();
        let extra=atto_compiler::parser::Parser::new(tokens).parse_program().unwrap();
        assert!(super::super::check::check_native_portable_provider_candidate(&extra).is_err());
        assert!(compile_portable(&src.replace("pub fnc","fnc"),"pkg","1.0.0","billing","value").is_err());
        println!("LLVM_PORTABLE_PROVIDER_IR_PASS");
    }
    #[test]
    fn qualified_llvm_provider_identity_and_ir(){
        let src="namespace billing;\npub fnc value(): int { return 4294967298; }\n";
        let a=compile(src,"pkg","1.0.0","billing","value").unwrap();
        let b=compile(src,"pkg","2.0.0","billing","value").unwrap();
        let name=export_name("pkg","1.0.0","billing","value").unwrap();
        assert_eq!(name,"atto_pkg_v1_706b67_312e302e30_62696c6c696e67_76616c7565_llvm_i64ret0");
        assert!(a.contains(&format!("define i64 @{name}()")));
        assert!(!a.contains("define i32 @main()"));
        assert_ne!(a,b);
        assert_eq!(a,compile(src,"pkg","1.0.0","billing","value").unwrap());
        for invalid in [src.replace("pub fnc","fnc"),src.replace("billing","other"),
            src.replace("()","(int x)"),src.replace("4294967298","42; } fnc x(): int {return 0"),
            src.replace("4294967298","1/*2*/"),src.replace("4294967298","9223372036854775808")] {
            assert!(compile(&invalid,"pkg","1.0.0","billing","value").is_err(),"{invalid}");
        }
        assert!(export_name("a/b","1","billing","value").is_err());
        assert!(export_name("pkg","1_2","billing","value").is_err());
        println!("LLVM_QUALIFIED_PROVIDER_IR_PASS");
    }
}
