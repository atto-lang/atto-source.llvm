//! Trusted Linux host persistence, not an untrusted object loader. The owner
//! protects root and ancestors, the compiler and all toolchain dependencies.
//! The caller pin identifies the immutable installation closure (including
//! linker, sysroot, shared libraries, environment and workspace policy).
//! Hashes detect accidental corruption, not an attacker able to rewrite files.
use super::*;
use std::{io::Write, os::unix::{fs::{MetadataExt,OpenOptionsExt},ffi::OsStrExt},
    process::Stdio};
const MAGIC:&[u8]=b"ATTO-NATIVE-OBJECT-GENERATION-V1\0";
const MAX_FILE:usize=MAX_RETAINED+64*1024;
const MAX_ID:usize=8192;
const MAX_PART:usize=4*1024*1024;

fn error(msg:&str)->String{format!("E_INCREMENTAL_STORE: {msg}")}
fn checksum(input:&[u8])->Result<Vec<u8>,String>{
    let mut child=Command::new("/usr/bin/sha256sum").stdin(Stdio::piped())
        .stdout(Stdio::piped()).spawn().map_err(|e|e.to_string())?;
    let written=child.stdin.take().ok_or_else(||error("checksum stdin"))?.write_all(input);
    let output=child.wait_with_output().map_err(|e|e.to_string())?;
    written.map_err(|e|e.to_string())?;
    digest_output(output)
}
fn digest_output(output:std::process::Output)->Result<Vec<u8>,String>{
    let hex=output.stdout.get(..64).ok_or_else(||error("checksum output"))?;
    if !output.status.success()||!hex.iter().all(|b|b.is_ascii_digit()||(b'a'..=b'f').contains(b)){
        return Err(error("checksum output"));
    }
    Ok(hex.to_vec())
}
fn file_digest(path:&Path)->Result<Vec<u8>,String>{
    digest_output(Command::new("/usr/bin/sha256sum").arg("--").arg(path).output().map_err(|e|e.to_string())?)
}
fn push(out:&mut Vec<u8>,field:&[u8])->Result<(),String>{
    let n=u32::try_from(field.len()).map_err(|_|error("field limit"))?;
    if out.len().saturating_add(4).saturating_add(field.len())>MAX_FILE-64{return Err(error("generation limit"));}
    out.extend(n.to_be_bytes());out.extend(field);Ok(())
}
fn take<'a>(data:&mut &'a [u8],n:usize)->Result<&'a [u8],String>{
    if n>data.len(){return Err(error("truncated generation"));}
    let (head,tail)=data.split_at(n);*data=tail;Ok(head)
}
fn count(data:&mut &[u8])->Result<usize,String>{
    Ok(u32::from_be_bytes(take(data,4)?.try_into().unwrap()) as usize)
}
fn field<'a>(data:&mut &'a [u8],limit:usize)->Result<&'a [u8],String>{
    let n=count(data)?;
    if n>limit{return Err(error("field limit"));}
    take(data,n)
}
fn identity(session:&NativeObjectSession,scope:&str,pin:&[u8;32])->Result<Vec<u8>,String>{
    if scope.is_empty()||scope.len()>512||scope.bytes().any(|b|b<32||b==127)||pin.iter().all(|b|*b==0){
        return Err(error("invalid workspace scope or installation pin"));
    }
    let mut out=Vec::new();
    for value in [scope.as_bytes(),pin.as_slice(),TARGET.as_bytes(),b"closed-core-hidden-symbols-O0-v1",
        session.clang.as_os_str().as_bytes(),session.version.as_slice(),
        file_digest(&session.clang)?.as_slice(),
        file_digest(&std::env::current_exe().map_err(|e|e.to_string())?)?.as_slice()]{
        push(&mut out,value)?;
    }
    if out.len()>MAX_ID{return Err(error("identity limit"));}
    Ok(out)
}
fn encode(id:&[u8],entries:&BTreeMap<String,Vec<u8>>)->Result<Vec<u8>,String>{
    if entries.len()>129{return Err(error("entry count"));}
    let mut out=MAGIC.to_vec();
    push(&mut out,id)?;
    out.extend((entries.len() as u32).to_be_bytes());
    let mut total=0usize;
    for (key,object) in entries{
        total=total.saturating_add(key.len()).saturating_add(object.len());
        if key.is_empty()||key.len()>MAX_PART||object.is_empty()||object.len()>MAX_OBJECT||total>MAX_RETAINED{
            return Err(error("retention limit"));
        }
        push(&mut out,key.as_bytes())?;push(&mut out,object)?;
    }
    let digest=checksum(&out)?;
    out.extend(digest);
    Ok(out)
}
fn decode(bytes:&[u8],id:&[u8])->Result<BTreeMap<String,Vec<u8>>,String>{
    if bytes.len()<MAGIC.len()+64||bytes.len()>MAX_FILE{return Err(error("generation size"));}
    let (payload,digest)=bytes.split_at(bytes.len()-64);
    if checksum(payload)?.as_slice()!=digest{return Err(error("generation checksum mismatch"));}
    let mut data=payload;
    if take(&mut data,MAGIC.len())?!=MAGIC{return Err(error("generation version"));}
    let prior=field(&mut data,MAX_ID)?;
    if prior!=id{return Ok(BTreeMap::new());}
    let n=count(&mut data)?;
    if n>129{return Err(error("entry count"));}
    let mut result=BTreeMap::new();
    let mut total=0usize;
    for _ in 0..n{
        let key=field(&mut data,MAX_PART)?;
        let object=field(&mut data,MAX_OBJECT)?;
        total=total.saturating_add(key.len()).saturating_add(object.len());
        if key.is_empty()||object.is_empty()||total>MAX_RETAINED{return Err(error("retention limit"));}
        let key=std::str::from_utf8(key).map_err(|_|error("partition UTF-8"))?.to_owned();
        if result.insert(key,object.to_vec()).is_some(){return Err(error("duplicate partition"));}
    }
    if !data.is_empty(){return Err(error("trailing generation bytes"));}
    Ok(result)
}
struct Lock(PathBuf);
impl Drop for Lock{fn drop(&mut self){let _=fs::remove_file(&self.0);}}
fn acquire(root:&Path)->Result<Lock,String>{
    let meta=fs::symlink_metadata(root).map_err(|e|e.to_string())?;
    let scratch=Scratch::new()?;
    let uid=fs::metadata(&scratch.0).map_err(|e|e.to_string())?.uid();
    if !root.is_absolute()||!meta.is_dir()||meta.uid()!=uid||meta.mode()&0o077!=0{
        return Err(error("private owner directory required"));
    }
    let path=root.join(".generation.lock");
    fs::OpenOptions::new().write(true).create_new(true).mode(0o600).open(&path)
        .map_err(|e|if e.kind()==std::io::ErrorKind::AlreadyExists{error("generation busy; offline cleanup of abandoned locks only")}else{e.to_string()})?;
    Ok(Lock(path))
}
fn existing(path:&Path,uid:u32)->Result<Option<Vec<u8>>,String>{
    match fs::symlink_metadata(path){
        Err(e) if e.kind()==std::io::ErrorKind::NotFound=>Ok(None),
        Err(e)=>Err(e.to_string()),
        Ok(meta)=>{
            if !meta.is_file()||meta.uid()!=uid||meta.mode()&0o077!=0||meta.nlink()!=1||meta.len()>MAX_FILE as u64{
                return Err(error("private regular generation required"));
            }
            Ok(Some(read_bounded(path,MAX_FILE)?))
        }
    }
}
fn publish(root:&Path,bytes:&[u8])->Result<(),String>{
    let path=root.join(".generation.pending");
    let mut file=fs::OpenOptions::new().write(true).create_new(true).mode(0o600).open(&path).map_err(|e|e.to_string())?;
    let pending=Lock(path.clone());
    file.write_all(bytes).map_err(|e|e.to_string())?;
    file.sync_all().map_err(|e|e.to_string())?;
    drop(file);
    fs::rename(&path,root.join("generation.bin")).map_err(|e|e.to_string())?;
    drop(pending);
    fs::File::open(root).and_then(|dir|dir.sync_all())
        .map_err(|e|error(&format!("publication durability uncertain after rename: {e}")))?;
    Ok(())
}
/// One private workspace directory; cooperative writers serialized over
/// read, compile, link and publish. Stale abandoned locks require offline
/// operator recovery. No independent anti-rollback or hostile-writer claim.
pub fn build_persistent(clang:&Path,root:&Path,scope:&str,pin:&[u8;32],source:&str,cold:bool)->Result<NativeBuild,String>{
    build_persistent_checked(clang,root,scope,pin,source,cold,|_|Ok(()))
}
/// Trusted host validation while the cooperative writer lock is held.
/// No persistent bytes change when validation rejects the linked candidate.
/// The callback must not modify the cache or installation; it is not a sandbox.
pub fn build_persistent_checked(clang:&Path,root:&Path,scope:&str,pin:&[u8;32],source:&str,cold:bool,
    validate:impl FnOnce(&NativeBuild)->Result<(),String>)->Result<NativeBuild,String>{
    let _lock=acquire(root)?;
    let mut session=NativeObjectSession::new(clang)?;
    let id=identity(&session,scope,pin)?;
    let path=root.join("generation.bin");
    let uid=fs::metadata(root).map_err(|e|e.to_string())?.uid();
    // Even a cold repair may not replace a nonregular or foreign file.
    let old=existing(&path,uid)?;
    if !cold{
        if let Some(bytes)=&old{session.previous=decode(bytes,&id)?;}
    }
    let mut result=session.build(source,cold)?;
    let mut result=session.build_checked(source,cold,validate)?;
    if identity(&session,scope,pin)?!=id{return Err(error("installation changed during build"));}
    if result.retained{
        match encode(&id,&session.previous){
            Ok(bytes)=>{if old.as_deref()!=Some(bytes.as_slice()){publish(root,&bytes)?;}},
            Err(e) if e==error("generation limit")||e==error("retention limit")=>result.retained=false,
            Err(e)=>return Err(e),
        }
    }
    Ok(result)
}

#[cfg(test)]
mod tests{
    use super::*;
    use std::os::unix::fs::PermissionsExt;
    const A:&str="fnc f(int x): int { return x + 39; } fnc g(): int { return f(1) + 1; } pub fnc main(): int { return g() + 1; }";
    const REVERSED:&str="pub fnc main(): int { return g() + 1; } fnc g(): int { return f(1) + 1; } fnc f(int x): int { return x + 39; }";
    fn clang()->PathBuf{
        if let Some(p)=std::env::var_os("ATTO_TEST_CLANG"){return p.into();}
        std::env::split_paths(&std::env::var_os("PATH").unwrap()).map(|p|p.join("clang"))
            .find(|p|p.is_absolute()&&p.is_file()).unwrap()
    }
    fn run(bytes:&[u8])->i32{
        let scratch=Scratch::new().unwrap();let path=scratch.0.join("guest");
        fs::write(&path,bytes).unwrap();fs::set_permissions(&path,fs::Permissions::from_mode(0o700)).unwrap();
        Command::new(path).status().unwrap().code().unwrap()
    }
    fn build(root:&Path,source:&str,pin:&[u8;32],cold:bool)->Result<NativeBuild,String>{
        build_persistent(&clang(),root,"workspace:example",pin,source,cold)
    }
    #[test]
    fn persistent_checked_publication_preserves_absent_and_prior(){
        let scratch=Scratch::new().unwrap();let root=&scratch.0;
        let path=root.join("generation.bin");
        let reject=|candidate:&NativeBuild|{
            assert_eq!(run(&candidate.executable),42);
            Err("host rejected initial".into())
        };
        assert_eq!(build_persistent_checked(&clang(),root,"workspace:example",&[1;32],A,false,reject).unwrap_err(),"host rejected initial");
        assert!(!path.exists());
        assert!(!root.join(".generation.lock").exists());
        build(root,A,&[1;32],false).unwrap();
        let old=fs::read(&path).unwrap();
        let inode=fs::metadata(&path).unwrap().ino();
        let edit=A.replace("x + 39","x + 40");
        let reject_edit=|candidate:&NativeBuild|{
            assert_eq!((candidate.compiled,candidate.reused),(1,3));
            assert_eq!(run(&candidate.executable),43);
            Err("host rejected edit".into())
        };
        assert_eq!(build_persistent_checked(&clang(),root,"workspace:example",&[1;32],&edit,false,reject_edit).unwrap_err(),"host rejected edit");
        assert_eq!(fs::read(&path).unwrap(),old);
        assert_eq!(fs::metadata(&path).unwrap().ino(),inode);
        assert_eq!(build(root,A,&[1;32],false).unwrap().reused,4);
        let reject_cold=|candidate:&NativeBuild|{
            assert_eq!((candidate.compiled,candidate.reused),(4,0));
            assert_eq!(run(&candidate.executable),43);
            Err("host rejected cold edit".into())
        };
        assert_eq!(build_persistent_checked(&clang(),root,"workspace:example",&[1;32],&edit,true,reject_cold).unwrap_err(),"host rejected cold edit");
        assert_eq!(fs::read(&path).unwrap(),old);
        assert_eq!(fs::metadata(&path).unwrap().ino(),inode);
        assert!(!root.join(".generation.lock").exists());
        assert_eq!(build(root,A,&[1;32],false).unwrap().reused,4);
        let accepted=build_persistent_checked(&clang(),root,"workspace:example",&[1;32],&edit,false,|candidate|{
            assert_eq!(run(&candidate.executable),43);Ok(())
        }).unwrap();
        assert_eq!((accepted.compiled,accepted.reused),(1,3));
        let warm=build_persistent_checked(&clang(),root,"workspace:example",&[1;32],&edit,false,|candidate|{
            assert_eq!((candidate.compiled,candidate.reused),(0,4));
            assert_eq!(run(&candidate.executable),43);Ok(())
        }).unwrap();
        assert_eq!(warm.reused,4);
        println!("LLVM_CHECKED_PERSISTENT|initial=absent|edit=preserved|warm_hit=validated|guest=42/43");
    }
    #[test]
    fn persistent_restart_native_guest(){
        if let Some(root)=std::env::var_os("ATTO_NATIVE_RESTART_ROOT"){
            let r=build(Path::new(&root),REVERSED,&[1;32],false).unwrap();
            assert_eq!((r.compiled,r.reused,r.retained),(0,4,true));assert_eq!(run(&r.executable),42);
            println!("NATIVE_OBJECT_RESTART=4/4|guest=42");return;
        }
        let scratch=Scratch::new().unwrap();
        let a=build(&scratch.0,A,&[1;32],false).unwrap();
        assert_eq!((a.compiled,a.reused,a.retained),(4,0,true));assert_eq!(run(&a.executable),42);
        let path=scratch.0.join("generation.bin");let old=fs::read(&path).unwrap();let inode=fs::metadata(&path).unwrap().ino();
        let child=Command::new(std::env::current_exe().unwrap())
            .args(["--exact","incremental_objects::persistent::tests::persistent_restart_native_guest","--nocapture"])
            .env("ATTO_NATIVE_RESTART_ROOT",&scratch.0).output().unwrap();
        assert!(child.status.success(),"{}",String::from_utf8_lossy(&child.stdout));
        assert!(String::from_utf8_lossy(&child.stdout).contains("NATIVE_OBJECT_RESTART=4/4|guest=42"));
        assert_eq!(fs::read(&path).unwrap(),old);assert_eq!(fs::metadata(&path).unwrap().ino(),inode);
        let edit=REVERSED.replace("x + 39","x + 40");
        let b=build(&scratch.0,&edit,&[1;32],false).unwrap();
        assert_eq!((b.compiled,b.reused),(1,3));assert_eq!(run(&b.executable),43);
        let cold=build(&scratch.0,&edit,&[1;32],true).unwrap();
        assert_eq!((cold.compiled,cold.reused),(4,0));assert_eq!(run(&cold.executable),43);
        println!("NATIVE_OBJECT_PERSISTENT_EDIT=1/3|guest=43");
    }
    #[test]
    fn persistent_identity_rollback_and_corruption(){
        let scratch=Scratch::new().unwrap();let root=&scratch.0;
        build(root,A,&[1;32],false).unwrap();
        let path=root.join("generation.bin");let old=fs::read(&path).unwrap();
        assert!(build(root,&A.replace("f(1)","missing(1)"),&[1;32],false).is_err());
        assert_eq!(fs::read(&path).unwrap(),old);
        let lock=acquire(root).unwrap();
        assert!(build(root,A,&[1;32],false).unwrap_err().contains("busy"));
        drop(lock);assert_eq!(fs::read(&path).unwrap(),old);
        let r=build(root,A,&[2;32],false).unwrap();assert_eq!((r.compiled,r.reused),(4,0));
        let mut corrupt=fs::read(&path).unwrap();corrupt[30]^=1;fs::write(&path,&corrupt).unwrap();
        assert!(build(root,A,&[2;32],false).unwrap_err().contains("checksum mismatch"));
        assert_eq!(fs::read(&path).unwrap(),corrupt);
        assert_eq!(build(root,A,&[2;32],true).unwrap().compiled,4);
        assert_eq!(build(root,A,&[2;32],false).unwrap().reused,4);
    }
    #[test]
    fn bounded_generation_reader(){
        let entries=BTreeMap::from([("partition".to_owned(),vec![1,2,3])]);
        let encoded=encode(b"identity",&entries).unwrap();
        assert_eq!(decode(&encoded,b"identity").unwrap(),entries);
        assert!(decode(&encoded,b"other").unwrap().is_empty());
        for end in [0,10,encoded.len()-1]{assert!(decode(&encoded[..end],b"identity").is_err());}
        let mut payload=encoded[..encoded.len()-64].to_vec();payload.push(0);
        let digest=checksum(&payload).unwrap();payload.extend(digest);
        assert!(decode(&payload,b"identity").is_err());
    }
}
