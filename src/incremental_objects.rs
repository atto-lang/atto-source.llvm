//! Opt-in host-only freestanding scalar object reuse. Full source/typed
//! admission and IR emission precede every build. No guest heap or JIT.
//! Assumes an immutable trusted local Clang/linker installation and host
//! environment for the life of a session. No persisted/imported object bytes.
use crate::{compile_ir_impl, LibraryProfile};
use std::{collections::BTreeMap, fs, io::Read, path::{Path,PathBuf},
    process::Command, sync::atomic::{AtomicU64,Ordering}};

#[path = "incremental_object_store.rs"]
mod persistent;
pub use persistent::{build_persistent,build_persistent_checked};

#[path = "left_right_metadata.rs"]
pub mod metadata;
use std::sync::Arc;
use metadata::{Store, Snapshot, Publish, Step};

/// Read-only successful-build receipt. Generation counts successful builds
/// (including warm hits), not distinct source edits or durable commits.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BuildMetadata {
    pub generation: u64,
    pub compiled: u64,
    pub reused: u64,
    pub retained: u64,
    pub partitions: u64,
}
#[derive(Debug, Clone)]
pub struct BuildObservation(Arc<Store<3>>);
impl BuildObservation {
    /// Slots 0 and 1 are trusted observation slots; 2 is reserved for writer.
    /// A detached receipt owns its copied data. No cache references escape.
    pub fn read(&self, slot: usize) -> Option<BuildMetadata> {
        if slot >= 2 { return None; }
        let s = self.0.read(slot)?;
        Some(BuildMetadata {
            generation: s.revision(),
            compiled: s.lookup(1).unwrap_or(0),
            reused: s.lookup(2).unwrap_or(0),
            retained: s.lookup(3).unwrap_or(0),
            partitions: s.lookup(4).unwrap_or(0),
        })
    }
    fn prepare(&self) -> Result<Snapshot,String> {
        if !matches!(self.0.step(),Step::Idle|Step::Repaired) {
            return Err("E_INCREMENTAL_OBJECT: observation repair pending".into());
        }
        let token = self.0.read(2).ok_or("E_INCREMENTAL_OBJECT: observation ticket exhausted")?;
        if token.revision()==u64::MAX {
            return Err("E_INCREMENTAL_OBJECT: observation revision exhausted".into());
        }
        Ok(token)
    }
    fn commit(&self, token: &Snapshot, result: &NativeBuild) {
        // Closed partition count is bounded by 129. Only the exclusive
        // session writer can publish or repair, so prepare reserves admission.
        let table = [(1,result.compiled as u64),(2,result.reused as u64),
            (3,u64::from(result.retained)),(4,(result.compiled+result.reused) as u64)];
        assert_eq!(self.0.publish(token,table),Publish::Published,"observation invariant");
    }
}

const MAX_RETAINED: usize=16*1024*1024;
const MAX_OBJECT: usize=2*1024*1024;
const MAX_BINARY: usize=16*1024*1024;
const TARGET: &str="x86_64-unknown-linux-gnu";
static SEQUENCE:AtomicU64=AtomicU64::new(0);

struct Scratch(PathBuf);
impl Scratch {
    fn new()->Result<Self,String>{
        use std::os::unix::fs::DirBuilderExt;
        for _ in 0..64 {
            let path=std::env::temp_dir().join(format!("atto-incremental-objects-{}-{}",std::process::id(),SEQUENCE.fetch_add(1,Ordering::Relaxed)));
            match fs::DirBuilder::new().mode(0o700).create(&path){
                Ok(())=>return Ok(Self(path)),
                Err(e) if e.kind()==std::io::ErrorKind::AlreadyExists=>continue,
                Err(e)=>return Err(e.to_string()),
            }
        }
        Err("E_INCREMENTAL_OBJECT: scratch directory unavailable".into())
    }
}
impl Drop for Scratch {fn drop(&mut self){let _=fs::remove_dir_all(&self.0);}}
fn read_bounded(path:&Path,limit:usize)->Result<Vec<u8>,String>{
    let mut bytes=Vec::new();
    fs::File::open(path).map_err(|e|e.to_string())?.take(limit as u64+1)
        .read_to_end(&mut bytes).map_err(|e|e.to_string())?;
    if bytes.is_empty()||bytes.len()>limit{return Err("E_INCREMENTAL_OBJECT: artifact size".into());}
    Ok(bytes)
}
#[derive(Debug)]
pub struct NativeObjectSession {
    clang:PathBuf,
    version:Vec<u8>,
    driver_digest:Vec<u8>,
    previous:BTreeMap<String,Vec<u8>>,
    observation:Option<BuildObservation>,
}
#[derive(Debug)]
pub struct NativeBuild {
    pub executable:Vec<u8>,
    pub compiled:usize,
    pub reused:usize,
    pub retained:bool,
}
fn version(clang:&Path)->Result<Vec<u8>,String>{
    let result=Command::new(clang).arg("--version").output().map_err(|e|e.to_string())?;
    if !result.status.success()||result.stdout.is_empty()||result.stdout.len()>16384{
        return Err("E_INCREMENTAL_OBJECT: invalid toolchain version".into());
    }
    Ok(result.stdout)
}
impl NativeObjectSession {
    pub fn new(clang:&Path)->Result<Self,String>{
        if !cfg!(all(target_os="linux",target_arch="x86_64"))||!clang.is_absolute(){
            return Err("E_INCREMENTAL_OBJECT: Linux x86_64 and absolute Clang path required".into());
        }
        let clang=fs::canonicalize(clang).map_err(|e|e.to_string())?;
        let driver_digest=persistent::file_digest(&clang)?;
        let version=version(&clang)?;
        Ok(Self{clang,version,driver_digest,previous:BTreeMap::new(),observation:None})
    }
    // A driver replacement can preserve the version banner. This checks
    // the driver itself, not its shared libraries, linker or environment.
    fn check_driver(&self) -> Result<(),String> {
        if persistent::file_digest(&self.clang)? != self.driver_digest {
            return Err("E_INCREMENTAL_OBJECT: toolchain changed".into());
        }
        Ok(())
    }
    pub fn new_observed(clang:&Path)->Result<(Self,BuildObservation),String>{
        let mut session=Self::new(clang)?;
        let observation=BuildObservation(Arc::new(Store::new(0,[(0,0);metadata::N]).expect("valid initial table")));
        session.observation=Some(observation.clone());
        Ok((session,observation))
    }
    pub fn build(&mut self,source:&str,cold:bool)->Result<NativeBuild,String>{
        self.build_checked(source,cold,|_|Ok(()))
    }
    /// Trusted host validation after actual linking, before replacing or
    /// evicting the previous object generation. Called even on warm hits.
    /// A returned error preserves the prior generation; no guest authority.
    pub fn build_checked(&mut self,source:&str,cold:bool,
        validate:impl FnOnce(&NativeBuild)->Result<(),String>)->Result<NativeBuild,String>{
        let observation=self.observation.as_ref().map(BuildObservation::prepare).transpose()?;
        let mut partitions=Vec::new();
        compile_ir_impl(source,LibraryProfile::FreestandingCore,None,Some(&mut partitions))?;
        if partitions.is_empty()||partitions.len()>129{
            return Err("E_INCREMENTAL_OBJECT: invalid partition count".into());
        }
        self.check_driver()?;
        if version(&self.clang)?!=self.version{return Err("E_INCREMENTAL_OBJECT: toolchain changed".into());}
        let scratch=Scratch::new()?;
        let mut next=BTreeMap::new();
        let mut paths=Vec::new();
        let mut total=0usize;
        let mut retained=true;
        let (mut compiled,mut reused)=(0,0);
        for (i,part) in partitions.into_iter().enumerate(){
            let output=scratch.0.join(format!("part-{i}.o"));
            let bytes=if let Some(bytes)=(!cold).then(||self.previous.get(&part)).flatten(){
                reused+=1;
                fs::write(&output,bytes).map_err(|e|e.to_string())?;
                bytes.clone()
            }else{
                let input=scratch.0.join(format!("part-{i}.ll"));
                fs::write(&input,part.as_bytes()).map_err(|e|e.to_string())?;
                let status=Command::new(&self.clang).args(["-target",TARGET,"-O0","-c","-x","ir"])
                    .arg(&input).arg("-o").arg(&output).status().map_err(|e|e.to_string())?;
                if !status.success(){return Err("E_INCREMENTAL_OBJECT: Clang object compilation failed".into());}
                compiled+=1;
                read_bounded(&output,MAX_OBJECT)?
            };
            total=total.saturating_add(part.len()).saturating_add(bytes.len());
            if total>MAX_RETAINED {retained=false;next.clear();}
            if retained{next.insert(part,bytes);}
            paths.push(output);
        }
        let binary=scratch.0.join("guest");
        let status=Command::new(&self.clang).args(["-target",TARGET,"-O0"])
            .args(&paths).arg("-o").arg(&binary).status().map_err(|e|e.to_string())?;
        if !status.success(){return Err("E_INCREMENTAL_OBJECT: native link failed".into());}
        let executable=read_bounded(&binary,MAX_BINARY)?;
        let candidate=NativeBuild{executable,compiled,reused,retained};
        self.check_driver()?;
        validate(&candidate)?;
        self.check_driver()?;
        // Publication only after actual successful link, bounded read and
        // trusted validation (including on non-retained candidates).
        self.previous=next;
        if let (Some(reader),Some(token))=(&self.observation,observation){reader.commit(&token,&candidate);}
        Ok(candidate)
    }
}

#[cfg(test)]
fn run_test_guest(path: &Path) -> i32 {
    // Concurrent forks can briefly retain a write descriptor until exec.
    // Retry only Linux ETXTBSY before launch. Never repeat a guest that ran.
    for attempt in 0..=5 {
        match Command::new(path).status() {
            Ok(status) => return status.code().expect("guest terminated by signal"),
            Err(e) if e.raw_os_error()==Some(26) && attempt<5 =>
                std::thread::sleep(std::time::Duration::from_millis(1 << attempt)),
            Err(e) => panic!("failed to launch test guest: {e}"),
        }
    }
    unreachable!()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{os::unix::fs::PermissionsExt,io::Write,process::Stdio};
    const A:&str="fnc f(int x): int { return x + 39; } fnc g(): int { return f(1) + 1; } pub fnc main(): int { return g() + 1; }";
    const B:&str="fnc f(int x): int { return x + 40; } fnc g(): int { return f(1) + 1; } pub fnc main(): int { return g() + 1; }";
    fn clang()->PathBuf{
        if let Some(p)=std::env::var_os("ATTO_TEST_CLANG"){return PathBuf::from(p);}
        std::env::split_paths(&std::env::var_os("PATH").expect("PATH")).map(|p|p.join("clang"))
            .find(|p|p.is_absolute()&&p.is_file()).expect("Clang required for native guest tests")
    }
    fn run(bytes:&[u8])->i32{
        let scratch=Scratch::new().unwrap();
        let path=scratch.0.join("guest");
        fs::write(&path,bytes).unwrap();
        fs::set_permissions(&path,fs::Permissions::from_mode(0o700)).unwrap();
        run_test_guest(&path)
    }
    fn monolithic(source:&str)->i32{
        let ir=crate::compile_ir_with_profile(source,LibraryProfile::FreestandingCore).unwrap();
        let scratch=Scratch::new().unwrap();
        let path=scratch.0.join("guest");
        let mut child=Command::new(clang()).args(["-target",TARGET,"-O0","-x","ir","-","-o"])
            .arg(&path).stdin(Stdio::piped()).spawn().unwrap();
        child.stdin.take().unwrap().write_all(ir.as_bytes()).unwrap();
        assert!(child.wait().unwrap().success());
        run_test_guest(&path)
    }
    #[test]
    fn same_version_driver_change_preserves_last_good_generation() {
        let scratch = Scratch::new().unwrap();
        let driver = scratch.0.join("driver");
        std::os::unix::fs::symlink(clang(), scratch.0.join("real")).unwrap();
        let original = "#!/bin/sh\nexec \"${0%/*}/real\" \"$@\"\n";
        let changed = format!("{original}# different installation\n");
        fs::write(&driver, original).unwrap();
        fs::set_permissions(&driver, fs::Permissions::from_mode(0o700)).unwrap();
        let (mut session, reader) = NativeObjectSession::new_observed(&driver).unwrap();
        assert_eq!(run(&session.build(A,false).unwrap().executable),42);
        let prior = reader.read(0).unwrap();
        fs::write(&driver, &changed).unwrap();
        assert_eq!(version(&driver).unwrap(), session.version);
        assert!(session.build(A,false).is_err_and(|e|e.contains("toolchain changed")));
        assert_eq!(reader.read(0).unwrap(),prior);
        fs::write(&driver, original).unwrap();
        let rejected = session.build_checked(B,false,|candidate| {
            assert_eq!(run(&candidate.executable),43);
            fs::write(&driver, &changed).unwrap();
            Ok(())
        });
        assert!(rejected.is_err_and(|e|e.contains("toolchain changed")));
        assert_eq!(reader.read(0).unwrap(),prior);
        fs::write(&driver, original).unwrap();
        let warm = session.build(A,false).unwrap();
        assert_eq!((warm.compiled,warm.reused,run(&warm.executable)),(0,4,42));
    }
    #[test]
    fn checked_publication_rejects_linked_candidate_and_validates_hits(){
        let mut session=NativeObjectSession::new(&clang()).unwrap();
        let a=session.build(A,false).unwrap();
        let mut called=false;
        let rejected=session.build_checked(B,false,|candidate|{
            called=true;
            assert_eq!((candidate.compiled,candidate.reused),(1,3));
            assert_eq!(run(&candidate.executable),43);
            Err("host validation rejected candidate".into())
        });
        assert!(called);
        assert_eq!(rejected.unwrap_err(),"host validation rejected candidate");
        let recovered=session.build(A,false).unwrap();
        assert_eq!((recovered.compiled,recovered.reused),(0,4));
        assert_eq!(run(&recovered.executable),42);
        let cold=session.build_checked(B,true,|candidate|{
            assert_eq!((candidate.compiled,candidate.reused),(4,0));
            assert_eq!(run(&candidate.executable),43);
            Err("reject cold edit".into())
        });
        assert_eq!(cold.unwrap_err(),"reject cold edit");
        let recovered_cold=session.build(A,false).unwrap();
        assert_eq!((recovered_cold.compiled,recovered_cold.reused),(0,4));
        assert_eq!(run(&recovered_cold.executable),42);
        let b=session.build_checked(B,false,|candidate|{
            assert_eq!(run(&candidate.executable),43);
            Ok(())
        }).unwrap();
        assert_eq!((b.compiled,b.reused),(1,3));
        let hit=session.build_checked(B,false,|candidate|{
            assert_eq!((candidate.compiled,candidate.reused),(0,4));
            assert_eq!(run(&candidate.executable),43);
            Err("reject warm hit".into())
        });
        assert_eq!(hit.unwrap_err(),"reject warm hit");
        assert_eq!(session.build(B,false).unwrap().reused,4);
        assert_eq!(run(&a.executable),42);
        println!("LLVM_CHECKED_MEMORY|rejected_edit=preserved|warm_hit=validated|guest=42/43");
    }

    #[test]
    fn observed_native_build_publication(){
        let (mut session,reader)=NativeObjectSession::new_observed(&clang()).unwrap();
        let zero=BuildMetadata{generation:0,compiled:0,reused:0,retained:0,partitions:0};
        assert_eq!(reader.read(0),Some(zero)); assert!(reader.read(2).is_none());
        session.build_checked(A,false,|candidate|{
            assert_eq!(run(&candidate.executable),42);
            let other=reader.clone();
            std::thread::spawn(move||assert_eq!(other.read(1),Some(zero))).join().unwrap();
            Ok(())
        }).unwrap();
        let first=BuildMetadata{generation:1,compiled:4,reused:0,retained:1,partitions:4};
        assert_eq!(reader.read(0),Some(first));
        let refused=session.build_checked(B,false,|candidate|{
            assert_eq!(run(&candidate.executable),43);
            assert_eq!(reader.read(1),Some(first));
            Err("observation reject".into())
        });
        assert_eq!(refused.unwrap_err(),"observation reject");
        assert_eq!(reader.read(0),Some(first));
        assert!(session.build("invalid source",false).is_err());
        assert_eq!(reader.read(0),Some(first));
        assert_eq!(session.build(A,false).unwrap().reused,4);
        assert_eq!(reader.read(0),Some(BuildMetadata{generation:2,compiled:0,reused:4,retained:1,partitions:4}));
        let edit=session.build_checked(B,false,|candidate|{assert_eq!(run(&candidate.executable),43);Ok(())}).unwrap();
        assert_eq!(edit.compiled,1);
        let last=BuildMetadata{generation:3,compiled:1,reused:3,retained:1,partitions:4};
        assert_eq!(reader.read(0),Some(last));
        drop(session);
        assert_eq!(reader.read(1),Some(last));
        println!("LLVM_LINKED_OBSERVATION_PASS guest=42/43 rejected=unchanged warm=published detached=valid");
    }

    #[test]
    fn named_literal_native_objects_and_parameter_identity(){
        let a="fnc f(int x,int y):int{return x-y;} fnc g():int{return f(y=2,x=42)+1;} pub fnc main():int{return g()+1;}";
        let b=a.replace("return x-y;","return x-y+1;");
        let mut s=NativeObjectSession::new(&clang()).unwrap();
        let first=s.build(a,false).unwrap();
        assert_eq!((first.compiled,first.reused),(4,0));
        assert_eq!(run(&first.executable),42);
        assert_eq!(monolithic(a),42);
        let ordered=a.replace("y=2,x=42","x:42,y:2");
        let hit=s.build(&ordered,false).unwrap();
        assert_eq!((hit.compiled,hit.reused),(0,4));
        assert_eq!(run(&hit.executable),42);
        let reversed=a.replace("f(int x,int y)","f(int y,int x)");
        let rebound=s.build(&reversed,false).unwrap();
        assert_eq!((rebound.compiled,rebound.reused),(2,2));
        assert_eq!(run(&rebound.executable),42);
        assert_eq!(monolithic(&reversed),42);
        let restored=s.build(a,false).unwrap();
        assert_eq!(run(&restored.executable),42);
        for bad in [
            a.replace("y=2,x=42","x=2,x=42"),
            a.replace("y=2,x=42","z=2,x=42"),
            a.replace("y=2,x=42","x=42"),
            a.replace("y=2,x=42","2,x=42"),
            a.replace("y=2,x=42","y=2,42"),
            a.replace("y=2,x=42","y=2,x=40+2"),
            a.replace("y=2,x=42","y=true,x=42"),
            a.replace("y=2,x=42","y=2,x=-42"),
            a.replace("f(int x,int y)","f(int z,int y)").replace("return x-y;","return z-y;"),
        ] {
            assert!(s.build(&bad,false).is_err(),"{bad}");
            assert_eq!(s.build(a,false).unwrap().reused,4);
        }
        let edited=s.build(&b,false).unwrap();
        assert_eq!((edited.compiled,edited.reused),(1,3));
        assert_eq!(run(&edited.executable),43);
        assert_eq!(monolithic(&b),43);
        assert_eq!(run(&s.build(&b,true).unwrap().executable),43);
        println!("NAMED_LITERAL_INCREMENTAL_PASS guests=42/43 permutation=0/4 rebind=2/2 negatives=9");
    }

    #[test]
    fn incremental_native_objects_execute_and_relink(){
        let mut session=NativeObjectSession::new(&clang()).unwrap();
        let a=session.build(A,false).unwrap();
        assert_eq!((a.compiled,a.reused,a.retained),(4,0,true));
        assert_eq!(run(&a.executable),monolithic(A));
        assert_eq!(run(&a.executable),42);
        let warm=session.build(A,false).unwrap();
        assert_eq!((warm.compiled,warm.reused),(0,4));
        assert_eq!(run(&warm.executable),42);
        let edit=session.build(B,false).unwrap();
        assert_eq!((edit.compiled,edit.reused),(1,3));
        assert_eq!(run(&edit.executable),43);
        assert_eq!(run(&edit.executable),monolithic(B));
        println!("LLVM_NATIVE_OBJECT_GUEST|initial=42|edit=43|compiled=1|reused=3");
        let cold=session.build(B,true).unwrap();
        assert_eq!((cold.compiled,cold.reused),(4,0));
        assert_eq!(run(&cold.executable),43);
    }
    #[test]
    fn declaration_permutations_reuse_native_objects(){
        let declarations=[
            "fnc f(int x): int { return x + 39; }",
            "fnc g(): int { return f(1) + 1; }",
            "pub fnc main(): int { return g() + 1; }",
        ];
        let mut session=NativeObjectSession::new(&clang()).unwrap();
        session.build(A,false).unwrap();
        for order in [[0,1,2],[0,2,1],[1,0,2],[1,2,0],[2,0,1],[2,1,0]]{
            let source=order.map(|i|declarations[i]).join(" ");
            let r=session.build(&source,false).unwrap();
            assert_eq!((r.compiled,r.reused,r.retained),(0,4,true),"{order:?}");
            assert_eq!(run(&r.executable),monolithic(&source));
            assert_eq!(run(&r.executable),42);
        }
        println!("LLVM_NATIVE_SYMBOL_PERMUTATIONS=6|compiled=0|reused=4");
    }

    #[test]
    fn invalid_edit_does_not_publish_and_abi_changes_are_selective(){
        let mut session=NativeObjectSession::new(&clang()).unwrap();
        session.build(A,false).unwrap();
        let invalid=A.replace("f(1)","missing(1)");
        assert_eq!(session.build(&invalid,false).unwrap_err(),
            crate::compile_ir_with_profile(&invalid,LibraryProfile::FreestandingCore).unwrap_err());
        let warm=session.build(A,false).unwrap();
        assert_eq!((warm.compiled,warm.reused),(0,4));
        let changed=A.replace("f(int x)","f(int x, int y)").replace("f(1)","f(1, 2)");
        let result=session.build(&changed,false).unwrap();
        assert_eq!((result.compiled,result.reused),(2,2));
        assert_eq!(run(&result.executable),monolithic(&changed));
        assert_eq!(run(&result.executable),42);
    }

    #[test]
    fn unrelated_declaration_changes_keep_existing_native_objects(){
        let mut session=NativeObjectSession::new(&clang()).unwrap();
        session.build(A,false).unwrap();
        let added=format!("fnc unused(int n): int {{ return n + 1; }} {A}");
        let b=session.build(&added,false).unwrap();
        assert_eq!((b.compiled,b.reused),(1,4));
        assert_eq!(run(&b.executable),monolithic(&added));
        let changed=added.replace("unused(int n)","unused(int n, int m)");
        let c=session.build(&changed,false).unwrap();
        assert_eq!((c.compiled,c.reused),(1,4));
        assert_eq!(run(&c.executable),42);
        let removed=session.build(A,false).unwrap();
        assert_eq!((removed.compiled,removed.reused),(0,4));
        assert_eq!(run(&removed.executable),42);
        println!("LLVM_NATIVE_SELECTIVE_ABI|add=1/4|change=1/4|remove=0/4");
    }
}
