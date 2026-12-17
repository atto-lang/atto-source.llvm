#!/usr/bin/env python3
"""Real Atto scalar guest, two separately compiled providers via a trusted C adapter."""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import re
import subprocess
import tempfile

def require(ok,message):
    if not ok:
        raise RuntimeError(message)

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--compiler",required=True,type=Path)
    parser.add_argument("--clang",required=True,type=Path)
    args=parser.parse_args()
    compiler=str(args.compiler.resolve(strict=True))
    clang=str(args.clang.resolve(strict=True))
    require(platform.system()=="Linux" and platform.machine()=="x86_64","Linux x86-64 only")
    env=dict(os.environ,LC_ALL="C")
    for key in ("LD_PRELOAD","LD_LIBRARY_PATH","LD_AUDIT"):
        env.pop(key,None)
    with tempfile.TemporaryDirectory(prefix="atto-mixed-fixture-") as tmp:
        root=Path(tmp)
        def write(p,s): (root/p).write_text(s)
        def digest(p): return hashlib.sha256((root/p).read_bytes()).hexdigest()
        def run(*argv,expected=0,output=None):
            p=subprocess.run(argv,cwd=root,env=env,capture_output=True,timeout=120)
            require(p.returncode==expected,f"{argv}: {p.returncode}: {p.stderr.decode(errors='replace')}")
            if output is not None: (root/output).write_bytes(p.stdout)
            return p.stdout,p.stderr
        (root/"lib").mkdir()
        write("adapter.c", "#include <stdint.h>\nextern int64_t atto_static_part(int64_t,int64_t);\nextern int64_t atto_shared_part(int64_t,int64_t);\nint64_t atto_add_i64(int64_t a,int64_t b){return atto_static_part(a,b)+atto_shared_part(a,b);}\n")
        write("exports.map","{ global: atto_shared_part; local: *; };\n")
        run(clang,"-std=c11","-Wall","-Wextra","-Werror","-O2","-fPIC","-c","adapter.c","-o","adapter.o")
        def provider(kind,offset):
            symbol=f"atto_{kind}_part"
            write(kind+".atto",f"pub fnc {symbol}(int a, int b): int {{ return a + b + {offset}; }}\n")
            ir,_=run(compiler,"--target=host",kind+".atto",output=kind+".ll")
            require(re.search(rb"^define (?:dso_local )?i64 @"+symbol.encode()+rb"\(i64 [^,]*, i64 [^)]*\)",ir,re.M),"provider ABI mismatch")
            require(not re.search(rb"^define .*@(?:main|__oreslang_guest_main)\(",ir,re.M),"unexpected library main")
            run(clang,"-O2","-Wno-override-module","-fPIC","-x","ir","-c",kind+".ll","-o",kind+".o")
            if kind=="static":
                (root/"lib/next.a").unlink(missing_ok=True)
                run("ar","rcs","lib/next.a","static.o")
                (root/"lib/next.a").replace(root/"lib/part.a")
            else:
                run(clang,"-shared","-Wl,-z,defs,-z,now","-Wl,--version-script=exports.map","-Wl,-soname,libpart.so.1","shared.o","-o","lib/next.so")
                exports,_=run("nm","-D","--defined-only","--format=posix","lib/next.so")
                require(len(exports.splitlines())==1 and exports.startswith(b"atto_shared_part T "),"unexpected export")
                (root/"lib/next.so").replace(root/"lib/libpart.so.1")
        provider("static",0)
        provider("shared",0)
        write("guest.atto","extern fnc atto_add_i64(int a, int b): int using ffi;\npub fnc main(): int using ffi { return atto_add_i64(10,11); }\n")
        ir,_=run(compiler,"--target=host","--ffi-grant=atto.math.i64.v1","guest.atto",output="guest.ll")
        require(b"declare i64 @atto_add_i64(i64, i64)" in ir and b"call i64 @atto_add_i64" in ir,"consumer FFI mismatch")
        run(clang,"-O2","-Wno-override-module","-x","ir","-c","guest.ll","-o","guest.o")
        def link():
            run(clang,"guest.o","adapter.o","lib/part.a","lib/libpart.so.1","-Wl,-rpath,$ORIGIN/lib","-Wl,-z,now","-o","guest")
            d,_=run("readelf","-d","guest")
            require(b"Shared library: [libpart.so.1]" in d,"missing dynamic provider dependency")
            symbols,_=run("nm","--defined-only","guest")
            require(re.search(rb" T atto_static_part$",symbols,re.M),"missing static provider")
        def verify(expected):
            out,err=run("./guest",expected=expected)
            require(not out and not err,"unexpected guest output")
        link()
        stable={p:digest(p) for p in ("guest.atto","guest.ll","guest.o","adapter.c","adapter.o","exports.map")}
        verify(42)
        initial=digest("guest")
        s0=digest("lib/part.a")
        d0=digest("lib/libpart.so.1")
        provider("shared",1)
        require(digest("lib/libpart.so.1")!=d0 and digest("lib/part.a")==s0,"unexpected provider identity")
        verify(43)
        require(digest("guest")==initial,"shared update relinked consumer")
        d1=digest("lib/libpart.so.1")
        provider("static",2)
        require(digest("lib/part.a")!=s0 and digest("lib/libpart.so.1")==d1,"unexpected provider identity")
        verify(43)
        link()
        verify(45)
        require(digest("guest")!=initial,"static relink failed to change executable")
        require(all(digest(p)==v for p,v in stable.items()),"consumer source, IR, object or adapter changed")
        print("MIXED_ATTO_PROVIDER_PASS initial=42 shared_update=43 static_before_relink=43 static_after_relink=45 stable_artifacts=6 consumer_recompiles=0 consumer_relinks=1")
if __name__=="__main__":
    main()
