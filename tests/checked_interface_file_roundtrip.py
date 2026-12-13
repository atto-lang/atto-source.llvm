#!/usr/bin/env python3
"""Round trip independently pinned compiler-generated interface files."""
import argparse
from pathlib import Path
import subprocess
import tempfile

def check(ok,message):
    if not ok:
        raise RuntimeError(message)

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--compiler",type=Path,required=True)
    p.add_argument("--clang",type=Path,required=True)
    a=p.parse_args()
    compiler=str(a.compiler.resolve(strict=True))
    clang=str(a.clang.resolve(strict=True))
    with tempfile.TemporaryDirectory(prefix="atto-interface-roundtrip-") as tmp:
        root=Path(tmp)
        def run(*cmd,expected=0):
            r=subprocess.run(cmd,cwd=root,capture_output=True,timeout=60)
            check(r.returncode==expected,f"{cmd}: {r.returncode}: {r.stderr!r}")
            return r.stdout
        for mode,module,value in (("cart1","cart",40),("cart2","cart",41),("tax1","tax",2)):
            source=root/(mode+".atto")
            source.write_text(f"define module {module} as pub fnc value(): int {{ return {value}; }} end\n",encoding="ascii")
            (root/(mode+".oresi")).write_bytes(run(compiler,"--selftest-interface-export",mode,source))
            (root/(mode+".ll")).write_bytes(run(compiler,"--selftest-interface-provider",mode,source))
            run(clang,"-O2","-x","ir","-c",mode+".ll","-o",mode+".o")
            source.unlink()
        check(not list(root.glob("*.atto")),"provider source still present")
        check((root/"cart1.oresi").read_bytes()==(root/"cart2.oresi").read_bytes(),"unstable interface")
        def consume(release,cart,tax):
            return run(compiler,"--selftest-interface-consumer-files",release,cart,tax)
        original=consume("1","cart1.oresi","tax1.oresi")
        revised=consume("2","cart2.oresi","tax1.oresi")
        check(original==revised,"compatible interface update changed consumer IR")
        check(original==run(compiler,"--selftest-interface-consumer","ok"),"file and baseline IR differ")
        (root/"consumer.ll").write_bytes(original)
        run(clang,"-O2","-x","ir","-c","consumer.ll","-o","consumer.o")
        stable=(root/"consumer.o").read_bytes()
        run(clang,"consumer.o","cart1.o","tax1.o","-o","old")
        run("./old",expected=42)
        run(clang,"consumer.o","cart2.o","tax1.o","-o","new")
        run("./new",expected=43)
        run("./old",expected=42)
        check((root/"consumer.o").read_bytes()==stable,"consumer object changed")
        # No arbitrary metadata is authorized; exact known interface bytes are required.
        for release,cart,tax in (
            ("3","cart1.oresi","tax1.oresi"),
            ("1","tax1.oresi","cart1.oresi"),
            ("1","missing.oresi","tax1.oresi"),
            ("1","cart1.oresi","missing.oresi"),
        ):
            r=subprocess.run([compiler,"--selftest-interface-consumer-files",release,cart,tax],cwd=root,capture_output=True,timeout=60)
            check(r.returncode!=0 and not r.stdout and bool(r.stderr),"invalid fixture emitted IR")
        print("CHECKED_INTERFACE_FILE_ROUNDTRIP_PASS native=42/43/42 stable_consumer=1 file_ir_equal=1 negative=4 provider_sources=ABSENT")
if __name__=="__main__":
    main()
