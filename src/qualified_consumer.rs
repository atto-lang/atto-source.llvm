//! Closed native consumer experiment with explicit host-pinned signatures.
//! No general import grammar, package discovery, provenance authentication or loader.
use super::{FunctionEmitter, Type, TExpr, TStmt, TE, BinOp};
use std::{collections::{BTreeMap,BTreeSet},fmt::Write as _};
fn deny(msg:&str)->String{format!("E_QUALIFIED_CONSUMER: {msg}")}
fn parse(source:&str)->Result<atto_compiler::ast::Program,String>{
    let toks=atto_compiler::lexer::lex(source).map_err(|e|e.to_string())?;
    super::admit_freestanding_tokens(&toks)?;
    atto_compiler::parser::Parser::new(toks).parse_program().map_err(|e|e.to_string())
}
fn validate(e:&TE, imports:&BTreeSet<u32>, used:&mut BTreeSet<u32>, budget:&mut usize, depth:usize)->Result<(),String>{
    *budget+=1;
    if *budget>256||depth>32||e.ty!=Type::Int{return Err(deny("closed integer expression budget/type"));}
    match &e.e {
        TExpr::I64(_)=>Ok(()),
        TExpr::Neg(x)=>validate(x,imports,used,budget,depth+1),
        TExpr::Bin(BinOp::Add|BinOp::Sub|BinOp::Mul|BinOp::Div,a,b)=>{
            validate(a,imports,used,budget,depth+1)?;
            validate(b,imports,used,budget,depth+1)
        }
        TExpr::Call(i,args) if args.is_empty()&&imports.contains(i)=>{used.insert(*i);Ok(())}
        _=>Err(deny("unsupported typed consumer expression")),
    }
}
pub(crate) fn compile(source:&str,bindings:&[String])->Result<String,String>{
    compile_impl(source,bindings,false,None)
}
pub(crate) fn compile_portable(source:&str,bindings:&[String])->Result<String,String>{
    compile_impl(source,bindings,true,None)
}
pub(crate) fn compile_portable_provider(source:&str,export:&str)->Result<String,String>{
    compile_impl(source,&[],true,Some(export))
}
fn compile_impl(source:&str,bindings:&[String],portable:bool,provider:Option<&str>)->Result<String,String>{
    if source.len()>4096||(bindings.is_empty()&&provider.is_none())||bindings.len()>16{return Err(deny("source or binding budget"));}
    let expr=source.strip_prefix("pub fnc main(): int { return ").and_then(|s|s.strip_suffix("; }\n"))
        .ok_or_else(||deny("exact closed main expression required"))?;
    if expr.is_empty()||expr.len()>1024||!expr.bytes().all(|b|b.is_ascii_alphanumeric()||b"_ +-*/()".contains(&b))
        ||expr.contains("//")||expr.contains("/*")||expr.contains("*/"){return Err(deny("closed expression syntax"));}
    let mut by_alias=BTreeMap::new();
    let mut identities=BTreeSet::new();
    for binding in bindings {
        if binding.len()>600{return Err(deny("binding size"));}
        let parts:Vec<_>=binding.split(':').collect();
        let [alias,package,version,ns,decl]=parts.as_slice() else{return Err(deny("alias:package:version:namespace:declaration required"));};
        if !alias.starts_with("pkg_")||alias.len()>128||alias.len()<=4
            ||!alias.bytes().all(|b|b.is_ascii_alphanumeric()||b==b'_'){return Err(deny("invalid binding alias"));}
        let export=if portable{
            super::qualified_provider::portable_name(package,version,ns,decl)?
        }else{super::qualified_provider::export_name(package,version,ns,decl)?};
        if !identities.insert(export.clone())||by_alias.insert((*alias).to_owned(),export).is_some(){
            return Err(deny("duplicate alias or identity"));
        }
    }
    // Parse the consumer independently. Import declarations are synthesized
    // solely for the existing typed checker; their placeholder bodies can
    // never be emitted. Only trusted explicit aliases enter the symbol map.
    let mut program=parse(source)?;
    if program.funcs.len()!=1||program.funcs[0].name!="main"||!program.classes.is_empty()
        ||!program.enums.is_empty()||!program.actors.is_empty()||program.actor_interface.is_some(){
        return Err(deny("unexpected consumer declarations"));
    }
    for alias in by_alias.keys(){
        let mut signature=parse(&format!("pub fnc {alias}(): int {{ return 0; }}"))?;
        if signature.funcs.len()!=1{return Err(deny("unexpected signature shape"));}
        program.funcs.push(signature.funcs.remove(0));
    }
    let typed=if portable{
        super::check::check_native_portable_scalar_candidate(&program)
    }else{super::check::check(&program)}.map_err(|e|e.to_string())?;
    if typed.funcs.len()!=1+by_alias.len()||!typed.imports.is_empty()||typed.heap||typed.strings||typed.guest_eh
        ||!typed.actors.is_empty()||!typed.globals.is_empty()||!typed.generators.is_empty()||!typed.data.is_empty(){
        return Err(deny("unexpected typed program"));
    }
    let mut symbols=Vec::new();
    let mut imports=BTreeSet::new();
    for (i,f) in typed.funcs.iter().enumerate(){
        if !f.params.is_empty()||f.ret!=Type::Int||!f.locals.is_empty(){return Err(deny("unexpected ABI"));}
        if i==typed.main as usize {
            if f.name!="main"{return Err(deny("main identity"));}
            symbols.push("atto_consumer_main_v1".into());
        }else{
            symbols.push(by_alias.get(&f.name).ok_or_else(||deny("unbound typed declaration"))?.clone());
            imports.insert(i as u32);
        }
    }
    let entry=typed.funcs.get(typed.main as usize).ok_or_else(||deny("missing entry"))?;
    let [TStmt::Return(Some(e))]=entry.body.as_slice() else{return Err(deny("exact typed return required"));};
    let mut used=BTreeSet::new();
    validate(e,&imports,&mut used,&mut 0,0)?;
    if used!=imports{return Err(deny("unused binding"));}
    if portable{
        return portable_ir(e,&symbols,&imports,provider);
    }
    let mut out=String::from("; Atto qualified closed consumer; independent imported code\n\
         declare void @llvm.trap()\n\
         declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n\
         declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n\
         declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n");
    for i in &imports {writeln!(out,"declare i64 @{}()",symbols[*i as usize]).map_err(|e|e.to_string())?;}
    let mut emitter=FunctionEmitter::new(&typed,entry)?;
    emitter.stable_symbols=Some(&symbols);
    let (body,callees)=emitter.emit_with_callees(typed.main as usize)?;
    let expected=imports.iter().map(|i|symbols[*i as usize].clone()).collect::<BTreeSet<_>>();
    if callees!=expected{return Err(deny("emitted call inventory mismatch"));}
    out.push_str(&body);
    out.push_str("define i32 @main() {\nentry:\n  %result = call i64 @atto_consumer_main_v1()\n  %code = trunc i64 %result to i32\n  ret i32 %code\n}\n");
    Ok(out)
}

// Deliberately restricted to the validated typed integer tree above.
// Separate status ABI avoids trapping across an independent library boundary.
fn portable_ir(e:&TE,symbols:&[String],imports:&BTreeSet<u32>,provider:Option<&str>)->Result<String,String>{
    struct Lower<'a>{out:String,next:u32,symbols:&'a[String],imports:&'a BTreeSet<u32>}
    impl Lower<'_>{
        fn id(&mut self)->u32{self.next+=1;self.next}
        fn line(&mut self,s:impl AsRef<str>){let _=writeln!(self.out,"  {}",s.as_ref());}
        fn checked(&mut self,op:&str,a:&str,b:&str)->String{
            let n=self.id();
            self.line(format!("%pair{n} = call {{ i64, i1 }} @llvm.{op}.with.overflow.i64(i64 {a}, i64 {b})"));
            self.line(format!("%bad{n} = extractvalue {{ i64, i1 }} %pair{n}, 1"));
            self.line(format!("br i1 %bad{n}, label %overflow, label %ok{n}"));
            let _=writeln!(self.out,"ok{n}:");
            self.line(format!("%value{n} = extractvalue {{ i64, i1 }} %pair{n}, 0"));
            format!("%value{n}")
        }
        fn expr(&mut self,e:&TE)->Result<String,String>{
            match &e.e {
                TExpr::I64(v)=>Ok(v.to_string()),
                TExpr::Neg(x)=>{let v=self.expr(x)?;Ok(self.checked("ssub","0",&v))}
                TExpr::Bin(op,a,b)=>{
                    let a=self.expr(a)?;
                    let b=self.expr(b)?;
                    match op{
                        BinOp::Add=>Ok(self.checked("sadd",&a,&b)),
                        BinOp::Sub=>Ok(self.checked("ssub",&a,&b)),
                        BinOp::Mul=>Ok(self.checked("smul",&a,&b)),
                        BinOp::Div=>{
                            let n=self.id();
                            self.line(format!("%zero{n} = icmp eq i64 {b}, 0"));
                            self.line(format!("br i1 %zero{n}, label %division, label %nonzero{n}"));
                            let _=writeln!(self.out,"nonzero{n}:");
                            self.line(format!("%min{n} = icmp eq i64 {a}, -9223372036854775808"));
                            self.line(format!("%neg{n} = icmp eq i64 {b}, -1"));
                            self.line(format!("%bad{n} = and i1 %min{n}, %neg{n}"));
                            self.line(format!("br i1 %bad{n}, label %overflow, label %ok{n}"));
                            let _=writeln!(self.out,"ok{n}:");
                            self.line(format!("%value{n} = sdiv i64 {a}, {b}"));
                            Ok(format!("%value{n}"))
                        }
                        _=>Err(deny("unsupported portable arithmetic")),
                    }
                }
                TExpr::Call(i,args) if args.is_empty()&&self.imports.contains(i)=>{
                    let name=self.symbols.get(*i as usize).ok_or_else(||deny("missing portable import"))?.clone();
                    let n=self.id();
                    self.line(format!("%scratch{n} = alloca i64, align 8"));
                    self.line(format!("store i64 0, ptr %scratch{n}, align 8"));
                    self.line(format!("%status{n} = call i32 @{name}(i64 0, i64 0, i64 0, i64 0, ptr %scratch{n})"));
                    self.line(format!("%good{n} = icmp eq i32 %status{n}, 0"));
                    self.line(format!("br i1 %good{n}, label %ok{n}, label %failed{n}"));
                    let _=writeln!(self.out,"failed{n}:");
                    self.line(format!("%known{n} = icmp ule i32 %status{n}, 2"));
                    self.line(format!("%normalized{n} = select i1 %known{n}, i32 %status{n}, i32 3"));
                    self.line(format!("ret i32 %normalized{n}"));
                    let _=writeln!(self.out,"ok{n}:");
                    self.line(format!("%value{n} = load i64, ptr %scratch{n}, align 8"));
                    Ok(format!("%value{n}"))
                }
                _=>Err(deny("unsupported portable expression")),
            }
        }
    }
    let mut out=String::from("declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)\n\
         declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)\n\
         declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)\n");
    for i in imports{let _=writeln!(out,"declare i32 @{}(i64, i64, i64, i64, ptr)",symbols[*i as usize]);}
    let name=provider.unwrap_or("atto_portable_consumer_v1");
    let linkage=if provider.is_some(){""}else{"internal "};
    let _=writeln!(out,"define {linkage}i32 @{name}(i64 %a, i64 %b, i64 %c, i64 %d, ptr %out) {{\nentry:");
    let mut lower=Lower{out,next:0,symbols,imports};
    let value=lower.expr(e)?;
    lower.line(format!("store i64 {value}, ptr %out, align 8"));
    lower.line("ret i32 0");
    lower.out.push_str("overflow:\n  ret i32 1\ndivision:\n  ret i32 2\n}\n");
    if provider.is_none(){
        lower.out.push_str("define i32 @main() {\nentry:\n  %out = alloca i64, align 8\n  store i64 0, ptr %out, align 8\n  %status = call i32 @atto_portable_consumer_v1(i64 0, i64 0, i64 0, i64 0, ptr %out)\n  %ok = icmp eq i32 %status, 0\n  br i1 %ok, label %success, label %failed\nsuccess:\n  %value = load i64, ptr %out, align 8\n  %code = trunc i64 %value to i32\n  ret i32 %code\nfailed:\n  ret i32 125\n}\n");
    }
    Ok(lower.out)
}

#[cfg(test)]
mod tests{
    use super::*;
    #[test]
    fn qualified_consumer_external_calls(){
        let src="pub fnc main(): int { return pkg_a()+pkg_b(); }\n";
        let a="pkg_a:pkg:1.0.0:billing:value".to_owned();
        let b="pkg_b:pkg:2.0.0:billing:value".to_owned();
        let ir=compile(src,&[a.clone(),b.clone()]).unwrap();
        assert_eq!(ir,compile(src,&[b.clone(),a.clone()]).unwrap());
        for v in ["1.0.0","2.0.0"]{
            let s=super::super::qualified_provider::export_name("pkg",v,"billing","value").unwrap();
            assert!(ir.contains(&format!("declare i64 @{s}()")));
            assert!(ir.contains(&format!("call i64 @{s}()")));
            assert!(!ir.contains(&format!("define i64 @{s}()")));
        }
        assert!(compile(src,&[a.clone()]).is_err());
        assert!(compile(src,&[a.clone(),a.clone()]).is_err());
        assert!(compile(src,&[a.clone(),b.replace("2.0.0","1.0.0")]).is_err());
        for bad in [src.replace("pkg_a()","pkg_a(1)"),src.replace("pkg_a()","pkg_a"),
            src.replace("pkg_b()","missing()"),src.replace("pkg_b()","2"),
            src.replace("pkg_a()","main()"),src.replace("pkg_a()","1/*2*/")]{
            assert!(compile(&bad,&[a.clone(),b.clone()]).is_err(),"{bad}");
        }
        let portable=compile_portable(src,&[a.clone(),b.clone()]).unwrap();
        assert_eq!(portable,compile_portable(src,&[b.clone(),a.clone()]).unwrap());
        assert!(portable.contains("_portable_i64a0"));
        assert!(portable.contains("ret i32 %normalized"));
        assert!(!portable.contains("llvm.trap"));
        assert!(compile_portable(src,&[a.clone()]).is_err());
        let provider=super::super::qualified_provider::compile_portable(
            "namespace billing;\npub fnc value(): int { return 1/0; }\n","pkg","1.0.0","billing","value").unwrap();
        assert!(provider.contains("ret i32 2"));
        assert!(super::super::check::check(&parse("pub fnc main(): int { return 1/0; }").unwrap()).is_err());
        assert!(compile_portable("pub fnc main(): int { return pkg_a()/pkg_b(); }\n",&[a.clone(),b.clone()]).is_ok());
        assert!(!provider.contains("llvm.trap"));
        assert!(!provider.contains("define i32 @main()"));
        println!("LLVM_PORTABLE_IR_PASS");
        println!("QUALIFIED_CONSUMER_IR_PASS external=2 negatives=9");
    }
}
