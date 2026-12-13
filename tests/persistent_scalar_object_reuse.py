#!/usr/bin/env python3
"""SELFTEST_ONLY private, sequential persistent object reuse; not production storage."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile

def require(ok, message):
    if not ok:
        raise RuntimeError(message)

def digest(b):
    return hashlib.sha256(b).hexdigest()

def run(root, env, *cmd, expected=0):
    result=subprocess.run(cmd,cwd=root,env=env,capture_output=True,timeout=120)
    require(result.returncode==expected,f"{cmd[0]} exited {result.returncode}: {result.stderr!r}")
    return result.stdout

def worker(a, env):
    root=a.root.resolve(strict=True)
    clang=str(a.clang.resolve(strict=True))
    compiler=str(a.compiler.resolve(strict=True))
    # Re-emit checked IR every time. Only backend object emission is cached.
    ir=run(root,env,compiler,"--selftest-interface-consumer-files",
        a.release,f"cart{a.release}.oresi","tax1.oresi")
    flags=[f"-O{a.opt}","-x","ir","-c"]
    witness=json.dumps({
        "schema":"atto-test-object-reuse-v1",
        "ir":digest(ir),"compiler":digest(Path(compiler).read_bytes()),
        "clang":digest(Path(clang).read_bytes()),
        "clang_version":run(root,env,clang,"--version").decode(),
        "target":run(root,env,clang,"-dumpmachine").decode(),
        "flags":flags,
    },sort_keys=True,separators=(",",":"))
    key=digest(witness.encode())
    # This DB is created and used only inside the test driver's private tempdir.
    # The stored checksum detects accidental corruption, not an untrusted writer.
    db=sqlite3.connect(root/(a.store+".sqlite"),timeout=15)
    try:
        db.execute("CREATE TABLE IF NOT EXISTS objects (k TEXT PRIMARY KEY, witness TEXT NOT NULL, digest TEXT NOT NULL, data BLOB NOT NULL)")
        row=db.execute("SELECT witness,digest,data FROM objects WHERE k=?",(key,)).fetchone()
        hit=row is not None
        if hit:
            require(row[0]==witness and row[1]==digest(row[2]),"inconsistent private cache record")
            obj=row[2]
        else:
            with tempfile.TemporaryDirectory(dir=root) as tmp:
                source=Path(tmp)/"consumer.ll"
                source.write_bytes(ir)
                output=Path(tmp)/"consumer.o"
                run(root,env,clang,*flags,str(source),"-o",str(output))
                obj=output.read_bytes()
            require(0<len(obj)<=4*1024*1024,"fixture object bound")
            with db:
                db.execute("INSERT INTO objects VALUES (?,?,?,?)",(key,witness,digest(obj),obj))
        require(0<len(obj)<=4*1024*1024,"fixture object bound")
    finally:
        db.close()
    output=root/(a.name+".o")
    output.write_bytes(obj)
    exe=root/a.name
    run(root,env,clang,str(output),f"cart{a.release}.o","tax1.o","-o",str(exe))
    run(root,env,str(exe),expected=41+int(a.release))
    print(json.dumps({"hit":hit,"key":key,"object":digest(obj),"executable":digest(exe.read_bytes()),
                      "exit":41+int(a.release)},sort_keys=True))

def driver(a,env):
    clang=str(a.clang.resolve(strict=True));compiler=str(a.compiler.resolve(strict=True))
    script=str(Path(__file__).resolve())
    with tempfile.TemporaryDirectory(prefix="atto-object-reuse-") as tmp:
        root=Path(tmp)
        for mode,module,value in (("cart1","cart",40),("cart2","cart",41),("tax1","tax",2)):
            source=root/(mode+".atto")
            source.write_text(f"define module {module} as pub fnc value(): int {{ return {value}; }} end\n",encoding="ascii")
            (root/(mode+".oresi")).write_bytes(run(root,env,compiler,"--selftest-interface-export",mode,str(source)))
            (root/(mode+".ll")).write_bytes(run(root,env,compiler,"--selftest-interface-provider",mode,str(source)))
            run(root,env,clang,"-O2","-x","ir","-c",mode+".ll","-o",mode+".o")
            source.unlink()
        require(not list(root.glob("*.atto")),"provider source present")
        def build(name,release,opt,store="cache"):
            data=run(root,env,sys.executable,script,"--compiler",compiler,"--clang",clang,
                "--root",str(root),"--name",name,"--release",release,"--opt",opt,"--store",store)
            result=json.loads(data)
            print(name,json.dumps(result,sort_keys=True))
            return result
        cold=build("cold","1","2")
        warm=build("warm","1","2")
        update=build("update","2","2")
        clean=build("clean","2","2","clean-cache")
        opt0=build("opt0","2","0")
        opt0warm=build("opt0warm","2","0")
        require([r["hit"] for r in (cold,warm,update,clean,opt0,opt0warm)]==[False,True,True,False,False,True],"cache decisions")
        require(cold["key"]==warm["key"]==update["key"]==clean["key"],"compatible body update key")
        require(cold["object"]==warm["object"]==update["object"]==clean["object"],"object equivalence")
        require(update["executable"]==clean["executable"],"clean incremental executable equivalence")
        require(opt0["key"]!=update["key"] and opt0warm["key"]==opt0["key"],"flags not represented")
        require(opt0["object"]==opt0warm["object"],"O0 warm object")
        # Deliberate test-owned accidental checksum inconsistency.
        with sqlite3.connect(root/"cache.sqlite") as db:
            db.execute("UPDATE objects SET digest=? WHERE k=?",("0"*64,cold["key"]))
        bad=subprocess.run([sys.executable,script,"--compiler",compiler,"--clang",clang,
            "--root",str(root),"--name","invalid","--release","2","--opt","2","--store","cache"],
            cwd=root,env=env,capture_output=True,timeout=120)
        require(bad.returncode!=0 and b"inconsistent private cache record" in bad.stderr
            and not (root/"invalid.o").exists(),"corrupt record not rejected")
        print("PERSISTENT_SCALAR_OBJECT_REUSE_PASS processes=6 hits=3 misses=3 clean_equal=1 invalid_record=1 frontend_reused=0")

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--compiler",required=True,type=Path)
    p.add_argument("--clang",required=True,type=Path)
    p.add_argument("--root",type=Path)
    p.add_argument("--name",choices=("cold","warm","update","clean","opt0","opt0warm","invalid"))
    p.add_argument("--release",choices=("1","2"))
    p.add_argument("--opt",choices=("0","2"))
    p.add_argument("--store",choices=("cache","clean-cache"))
    a=p.parse_args()
    env=dict(os.environ,LC_ALL="C")
    for key in ("LD_PRELOAD","LD_LIBRARY_PATH","LD_AUDIT"):
        env.pop(key,None)
    if a.root is None:
        driver(a,env)
    else:
        require(all((a.name,a.release,a.opt,a.store)),"worker arguments missing")
        worker(a,env)
if __name__=="__main__":
    main()
