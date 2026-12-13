//! Restricted closed scalar frontend/LLVM IR check, not general CLI parity.
use atto_compiler::{lexer::{self, Tok}, parser::Parser, check};
use std::{io::Read,path::Path};

fn identifier(s:&str)->bool {
    let mut b=s.bytes();
    s.len()<=128 && b.next().is_some_and(|c|c.is_ascii_alphabetic()||c==b'_')
        && b.all(|c|c.is_ascii_alphanumeric()||c==b'_')
}
fn failure(code:&str,phase:&str,message:&str)->i32 {
    eprintln!("{{\"schemaVersion\":1,\"code\":\"{code}\",\"severity\":\"error\",\"phase\":\"{phase}\",\"message\":\"{message}\",\"subject\":null,\"primary\":null,\"related\":[],\"fixes\":[]}}");
    2
}
pub fn run(args:&[String])->i32 {
    let unsupported=||failure("ATTO-E-CAPABILITY-UNSUPPORTED","capability","Portable diagnostic mapping unavailable in this closed scalar profile.");
    let io=||failure("ATTO-E-IO","io","Source input unavailable.");
    if args.len()!=3||args[1]!="--check"{return unsupported();}
    let path=Path::new(&args[2]);
    let Some(file)=path.file_name().and_then(|s|s.to_str()) else{return io();};
    let Some(stem)=file.strip_suffix(".atto") else{return io();};
    if !identifier(stem)||!std::fs::symlink_metadata(path).is_ok_and(|m|m.is_file()){return io();}
    let mut source=String::new();
    if std::fs::File::open(path).and_then(|f|f.take((atto_compiler::SOURCE_CAP+1) as u64).read_to_string(&mut source)).is_err()
        ||source.len()>atto_compiler::SOURCE_CAP||source.starts_with('\u{feff}')||source.contains('\0'){return io();}
    let Ok(tokens)=lexer::lex(&source) else{return unsupported();};
    let t:Vec<&Tok>=tokens.iter().map(|t|&t.tok).collect();
    if !matches!(t.as_slice(),[Tok::Ident(a),Tok::Ident(b),Tok::Ident(c),Tok::LParen,Tok::RParen,Tok::Colon,Tok::Ident(d),Tok::LBrace,Tok::Ident(e),Tok::Ident(_)|Tok::Int(Some(_)),Tok::Semi,Tok::RBrace,Tok::Eof] if a=="pub"&&b=="fnc"&&c=="main"&&d=="int"&&e=="return"){return unsupported();}
    // Capture the original token before passing ownership to the real parser.
    let primary=tokens[9].clone();
    let Ok(program)=Parser::new(tokens).parse_program() else{return unsupported();};
    match check::check(&program){
        Ok(_)=>match super::compile_ir(&source){Ok(_)=>0,Err(_)=>unsupported()},
        Err(d)=>{
            let Tok::Ident(name)=&primary.tok else{return unsupported();};
            if d.code!="E_UNBOUND"||d.unresolved_identifier.as_deref()!=Some(name.as_str())
                ||d.pos!=primary.pos||!identifier(name){return unsupported();}
            let (Some(row),Some(col))=(d.pos.line.checked_sub(1),d.pos.col.checked_sub(1)) else{return unsupported();};
            let Some(line)=source.split_inclusive('\n').nth(row as usize) else{return unsupported();};
            let Some((offset,_))=line.char_indices().nth(col as usize) else{return unsupported();};
            let start=source.split_inclusive('\n').take(row as usize).map(str::len).sum::<usize>()+offset;
            let end=start+name.len();
            if source.get(start..end)!=Some(name.as_str()){return unsupported();}
            eprintln!("{{\"schemaVersion\":1,\"code\":\"ATTO-E-NAME-UNRESOLVED\",\"severity\":\"error\",\"phase\":\"resolve\",\"message\":\"Cannot resolve name '{name}'.\",\"subject\":\"{name}\",\"primary\":{{\"file\":\"{file}\",\"startByte\":{start},\"endByte\":{end}}},\"related\":[],\"fixes\":[]}}");
            1
        }
    }
}
