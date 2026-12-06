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
}
#[cfg(test)]
mod tests{
    use super::*;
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
