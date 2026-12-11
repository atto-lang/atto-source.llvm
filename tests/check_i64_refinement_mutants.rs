// Emit exactly five valid-IR defect controls. The workflow must compile each
// successfully and demand an actual oracle mismatch, not a build failure.
use std::{env,fs,path::Path};
fn main() {
    let args:Vec<_>=env::args_os().collect();
    assert_eq!(args.len(),3,"usage: emit-mutants INPUT OUTPUT_DIR");
    let original=fs::read_to_string(&args[1]).expect("read reference");
    let dir=Path::new(&args[2]);
    fs::create_dir_all(dir).expect("create mutant directory");
    let mutants=[
        ("ignore-overflow","br i1 %overflow, label %bad, label %write","br label %write"),
        ("remainder-min-rejected","br i1 %ro, label %remzero, label %remsafe","br i1 %ro, label %bad, label %remsafe"),
        ("zero-misclassified","zero:\n  ret i32 2","zero:\n  ret i32 1"),
        ("error-output-clobber","bad:\n  ret i32 1","bad:\n  store i64 0, ptr %out\n  ret i32 1"),
        ("wrong-operation","%ap = call { i64, i1 } @llvm.sadd.with.overflow.i64","%ap = call { i64, i1 } @llvm.ssub.with.overflow.i64"),
    ];
    for (name,old,new) in mutants {
        assert_eq!(original.matches(old).count(),1,"non-unique anchor: {name}");
        fs::write(dir.join(format!("{name}.ll")),original.replacen(old,new,1)).expect("write mutant");
    }
}
