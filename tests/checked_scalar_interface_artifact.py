#!/usr/bin/env python3
"""Opt-in checked fixture export; no new production interface authority."""
import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile

def require(ok, message):
    if not ok:
        raise RuntimeError(message)

def canonical(module):
    def s(v):
        b=v.encode("ascii")
        return struct.pack(">I",len(b))+b
    return (b"ORESI\0\1"+s(module)+s("atto-llvm-1")+s("llvm-aot-v1")
            +s("ownership-strict-v1")+struct.pack(">I",2)
            +s(module)+b"\0"+s(module)+s("")
            +s(module)+b"\1"+s("value")+s("():int"))

def main():
    p=argparse.ArgumentParser()
    p.add_argument("--compiler",type=Path,required=True)
    a=p.parse_args()
    compiler=str(a.compiler.resolve(strict=True))
    with tempfile.TemporaryDirectory(prefix="atto-interface-artifact-") as tmp:
        root=Path(tmp)
        def run(mode,source,success=True,option="--selftest-interface-export"):
            r=subprocess.run([compiler,option,mode,str(source)],cwd=root,capture_output=True,timeout=60)
            require((r.returncode==0)==success,f"{mode}: {r.returncode} {r.stderr!r}")
            if success:
                require(not r.stderr,"unexpected diagnostic")
            else:
                require(not r.stdout and bool(r.stderr),"negative emitted bytes or lacked diagnostic")
            return r.stdout
        output={}
        source_digests={}
        for mode,module,value in (("cart1","cart",40),("cart2","cart",41),("tax1","tax",2)):
            source=root/(mode+".atto")
            source.write_text(f"define module {module} as pub fnc value(): int {{ return {value}; }} end\n",encoding="ascii")
            source_digests[mode]=hashlib.sha256(source.read_bytes()).hexdigest()
            output[mode]=run(mode,source)
            require(output[mode]==canonical(module),"noncanonical artifact")
            require(run(mode,source)==output[mode],"nondeterministic artifact")
            require(b"define i64 @__atto_slot_v1_" in run(mode,source,option="--selftest-interface-provider"),"checked provider IR missing")
        require(source_digests["cart1"]!=source_digests["cart2"],"body did not change")
        require(output["cart1"]==output["cart2"],"implementation edit changed interface")
        require(output["cart1"]!=output["tax1"],"module identity omitted")
        cart=root/"cart1.atto"
        for mode in ("stale","signature","unknown"):
            run(mode,cart,False)
        for text in (
            "define module cart as pub fnc value(): int { return 40; } end\n ",
            "define module cart as pub fnc value(): bool { return true; } end\n",
            "define module cart as fnc value(): int { return 40; } end\n",
        ):
            bad=root/"bad.atto"
            bad.write_text(text,encoding="ascii")
            run("cart1",bad,False)
        for mode in ("cart1","cart2","tax1"):
            print(mode, "source="+source_digests[mode], "interface="+hashlib.sha256(output[mode]).hexdigest())
        print("CHECKED_SCALAR_INTERFACE_ARTIFACT_PASS golden=3 repeat=3 provider_ir=3 negative=6 body_stable=1")
if __name__=="__main__":
    main()
