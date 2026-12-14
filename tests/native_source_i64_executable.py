#!/usr/bin/env python3
"""Compile and EXECUTE every reviewed signed-i64 expression via native LLVM ABI.

Compiles real Oreslang source with exported portable_i64_probe(): int, then
links compiler-generated LLVM IR to a fixed C harness that prints its i64
return (no lossy OS exit status). This is actual compiler+Clang execution,
not 7 compilations counted as 7 guest executions.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

BLOB = "bbc319c19ecd007109d33592e210091eb267e5a2"
BYTES_SHA256 = "39bddbe558ad1c336271f91e6403c4555f2f16a7ed33a3355ee897721b6ab02a"
CORPUS = Path(__file__).resolve().parents[1] / "contracts/v1/source-i64/portable-i64.v1.json"
ADMITTED = ("precedence","grouping","signed-multiplication","subtraction")
OTHERS = ("negative-result","max-minus-one","signed-minimum")
NEGATIVES = ("3/2","9223372036854775808")
# Shared parity expressions 34..41; native executable exit is the real oracle.
WAVE_SCALARS = (
    ("34", "(2 + 3) * 8 + 2"),
    ("35", "-(-42)"),
    ("36", "(100 - 16) - 42"),
    ("37", "-7 * -6"),
    ("38", "(7 - 14) * -6"),
    ("39", "9223372036854775807 - 9223372036854775765"),
    ("40", "-9223372036854775808 + 9223372036854775807 + 43"),
    ("41", "2 * (3 + 4) * 3"),
    ("50", "2 * 3 * 7"),
    ("51", "(0 - 7) * (0 - 6)"),
    ("52", "(21 + 21) + (0 - 0)"),
    ("53", "6 * 7"),
    ("54", "(-7) * (-6)"),
    ("55", "9223372036854775807 - 9223372036854775807 + 42"),
    ("56", "-9223372036854775808 - (-9223372036854775808) + 42"),
    ("57", "(100 - 58) * (0 + 1)"),
)


WAVE_SOURCE_SHA256 = {
    "34": "2d186d0c400c23c6fcdf1df963580351eacea82250097a1cd083a1cc308b40f5",
    "35": "73e5fc703df0b0d3af6898c156ff105ec28e8dfc639f2a02ccca0f1cd3c69dd8",
    "36": "2ca62fbe11d05cb219a4be255669842994c279e0e0a5208fbc3d3a0e4c047d29",
    "37": "efb740b31d72bfdc1eecc8a7eb87a7b84c8961f444fbbcc08a142ca54cf7c97b",
    "38": "391467d7baf7b84b339a63e55be2395d9a8a4d92b5719f249df428b34bac7ccd",
    "39": "d1fa2dc614cd61c442ab1bfa5683fac50cc9d72139e0dcdf0a67b3610d427bd6",
    "40": "0322dc2a7d48fed12d917aaaf2a50c025b77402a2b21fdbb87224fece59b44b0",
    "41": "3483cb15d4b2f2c24f90ba65e55e886b59eaea2190aa9c18f8ed10badba04e76",
    "50": "939b28fccd280d8a3690ebd4d874f263a9ddfe0c87d420d93b9bd684ffe34074",
    "51": "873112bfda242442d29a8b2ba9f74bc494db44e4e66ac51484ad886786bb525b",
    "52": "2ee8ae2204d348d177a995e1086543fbc9fcff3d66c80827d40468f2953a9157",
    "53": "171928949cd43a61f2072f311f94e27f697968848d07b1b90affc9e061d3c41e",
    "54": "61cf977237ae559e2a759efde340e31b62f95a244702b94f8641ff24931ebecf",
    "55": "a1da8a0e27b1a72a6371447868cd75d192f3b0da18122c53ac48cfc848f2320f",
    "56": "ea84b5d71bbb8a7356fe87b70c04a0518da28c53fb2e271d2b6429bbe6a44581",
    "57": "ba3cd5f0d90f7b6f9c4776561f5b7149dfd2c7d420492fe98df3f249a3fb9922",
}
IDS = ("precedence","grouping","signed-multiplication","subtraction",
       "negative-result","max-minus-one","signed-minimum")
# Main strict negatives (edeec90ad): unsupported division, out-of-range literal
# and the reserved legacy '%' operator must fail before any IR is emitted.
NEGATIVES = ("3/2","9223372036854775808","7%3","-7%-3","(8%3)*2","-9223372036854775808%-1")
C_DRIVER = r"""#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
extern int64_t portable_i64_probe(void);
int main(void) {
    const int64_t result = portable_i64_probe();
    return printf("%" PRId64 "\n", result) < 0 ? 1 : 0;
}
"""

def require(condition, message):
    if not condition:raise RuntimeError(message)

def invoke(args, timeout=30):
    return subprocess.run(args,stdin=subprocess.DEVNULL,capture_output=True,
                          timeout=timeout,check=False)

def cases():
    data=CORPUS.read_bytes()
    digest=hashlib.sha1(b"blob "+str(len(data)).encode()+b"\0"+data).hexdigest()
    require(0<len(data)<=8192 and digest==BLOB and
            hashlib.sha256(data).hexdigest()==BYTES_SHA256,
            "unreviewed portable source-i64 corpus")
    def unique(pairs):
        result={}
        for k,v in pairs:
            require(k not in result,"duplicate JSON property: "+k)
            result[k]=v
        return result
    record=json.loads(data.decode("utf-8"),object_pairs_hook=unique,
                      parse_constant=lambda n: require(False,"non-JSON constant "+n))
    require(type(record) is dict and set(record)=={"schema_version","status","scope","cases"},
            "unexpected source-i64 corpus fields")
    require(record["schema_version"]=="1.0.0" and record["status"]=="reference-only-not-compiled-execution",
            "unsupported source-i64 corpus schema/status")
    values=record["cases"]
    require(type(values) is list and len(values)==7,"source-i64 case count mismatch")
    for i,c in enumerate(values):
        require(type(c) is dict and set(c)=={"id","expression","expected"},"invalid case shape")
        require(c["id"]==IDS[i],"unexpected case ID or order")
        require(type(c["expression"]) is str and
                re.fullmatch(r"[0-9+*() \-]{1,256}",c["expression"]) is not None,
                "invalid arithmetic source")
        require(type(c["expected"]) is str and
                re.fullmatch(r"-?(?:0|[1-9][0-9]*)",c["expected"]) is not None and
                -(1<<63)<=int(c["expected"])<(1<<63),
                "out-of-range signed i64 expectation")
    return values

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--compiler",type=Path,required=True)
    parser.add_argument("--clang",type=Path,required=True)
    parser.add_argument("--report",type=Path)
    args=parser.parse_args()
    for program in (args.compiler,args.clang):
        # CMake's find_program(clang-18) is a distro symlink on Ubuntu;
        # resolve(strict=True) below pins the real binary that is hashed.
        require(program.is_file(),
                "real compiler and Clang binaries are required")
    compiler=args.compiler.resolve(strict=True)
    clang=args.clang.resolve(strict=True)
    manifest=cases()
    observed=[]
    with tempfile.TemporaryDirectory(prefix="oreslang-llvm-i64-native-") as td:
        root=Path(td)
        source=root/"case.ores"
        ir=root/"case.ll"
        driver=root/"driver.c"
        exe=root/"probe"
        driver.write_text(C_DRIVER,encoding="ascii")
        for item in manifest:
            program="pub fnc portable_i64_probe():int{return "+item["expression"]+";}\n"
            source.write_text(program,encoding="utf-8")
            compiled=invoke([str(compiler),str(source)])
            require(compiled.returncode==0 and compiled.stderr==b"" and
                    re.search(rb"define i64 @portable_i64_probe\(",compiled.stdout) is not None,
                    "native LLVM compiler did not emit an i64 guest symbol: "+
                    item["id"]+" "+repr(compiled.stderr[:1024]))
            require(b"define i32 @main(" not in compiled.stdout,
                    "test source unexpectedly emitted an OS main wrapper")
            ir.write_bytes(compiled.stdout)
            linked=invoke([str(clang),"-O1","-x","ir",str(ir),"-x","c",str(driver),
                           "-o",str(exe)])
            require(linked.returncode==0 and exe.is_file(),
                    "Clang failed to link actual LLVM IR: "+repr(linked.stderr[:1024]))
            observed=run([str(exe)])
            require(observed.returncode==expected and observed.stdout==b"" and observed.stderr==b"",
                    "native exit-code mismatch: "+case["id"]+" "+repr((observed.returncode,observed.stdout,observed.stderr)))
            observations.append({"case":case["id"],"observed_exit":observed.returncode,
                                 "source_sha256":hashlib.sha256(src.read_bytes()).hexdigest(),
                                 "llvm_ir_sha256":hashlib.sha256(compiled.stdout).hexdigest(),
                                 "native_executable_sha256":hashlib.sha256(exe.read_bytes()).hexdigest()})
        # Candidate five-backend scalar subset. Each case must link and execute;
        # a source-only parse, zero-step CI or host evaluation is not a pass.
        for case_id, expr in WAVE_SCALARS:
            # Identical UTF-8 bytes to the shared Oreslang programs/34..41;
            # a backend-specific wrapper is not an acceptable parity fixture.
            wave_source = ("// "+case_id+": candidate source-identical checked-i64 scalar program.\n"
                           "// Expected integer result 42; guest execution on each backend is unverified.\n"
                           "pub fnc main(): int { return "+expr+"; }\n")
            src.write_bytes(wave_source.encode("utf-8"))
            require(hashlib.sha256(src.read_bytes()).hexdigest()==WAVE_SOURCE_SHA256[case_id],
                    "native LLVM wave source bytes differ from canonical parity fixture "+case_id)
            compiled=run([str(compiler),str(src)])
            require(compiled.returncode==0 and b"define i32 @main(" in compiled.stdout,
                    "native LLVM compile rejected wave case "+case_id+" "+repr(compiled.stderr[:1024]))
            ir.write_bytes(compiled.stdout)
            linked=run([str(clang),"-O0","-x","ir",str(ir),"-o",str(exe)])
            require(linked.returncode==0 and exe.is_file(),
                    "Clang link failed wave case "+case_id+" "+repr(linked.stderr[:1024]))
            observed=run([str(exe)])
            require(observed.returncode==42 and observed.stdout==b"" and observed.stderr==b"",
                    "native LLVM runtime wave mismatch "+case_id)
            observations.append({"case":"wave/"+case_id,"observed_exit":observed.returncode,
                                 "source_sha256":hashlib.sha256(src.read_bytes()).hexdigest(),
                                 "llvm_ir_sha256":hashlib.sha256(compiled.stdout).hexdigest(),
                                 "native_executable_sha256":hashlib.sha256(exe.read_bytes()).hexdigest()})
        for expr in NEGATIVES:
            src.write_text("pub fnc main():int{return "+expr+";}\n",encoding="utf-8")
            rejected=run([str(compiler),str(src)])
            require(rejected.returncode!=0 and rejected.stdout==b"" and rejected.stderr,
                    "unsupported source generated native IR: "+expr)
    print(json.dumps({"kind":"native-llvm-compiled-os-exit-subset",
                      "source_corpus_blob":BLOB,"source_corpus_sha256":BYTES_SHA256,
                      "compiler_sha256":compiler_sha256,"clang_sha256":clang_sha256,
                      "executed_cases":len(observations), "wave_scalar_cases":len(WAVE_SCALARS),
                      "total_corpus_cases":7,"unexecuted_due_to_lossy_exit":list(OTHERS),
                      "skipped_tests":0,"observed":observations},
                     sort_keys=True))
                    "Clang failed to link real compiler IR: "+repr(linked.stderr[:1024]))
            process=invoke([str(exe)],timeout=10)
            expect=(item["expected"]+"\n").encode("ascii")
            require(process.returncode==0 and process.stdout==expect and
                    process.stderr==b"",
                    "full i64 native execution mismatch: "+item["id"]+
                    " "+repr((process.returncode,process.stdout,process.stderr)))
            observed.append({"id":item["id"],"signed_i64":item["expected"],
                             "source_sha256":hashlib.sha256(program.encode("utf-8")).hexdigest(),
                             "ir_sha256":hashlib.sha256(compiled.stdout).hexdigest(),
                             "linked_sha256":hashlib.sha256(exe.read_bytes()).hexdigest()})
        for expression in NEGATIVES:
            source.write_text("pub fnc portable_i64_probe():int{return "+expression+";}\n")
            rejected=invoke([str(compiler),str(source)])
            require(rejected.returncode==1 and rejected.stdout==b"" and
                    rejected.stderr.startswith(b"oreslang-llvmc: "),
                    "unexpected LLVM negative outcome (crash/noisy IR/no diagnostic): "+expression)
            if "%" in expression:
                require(b"'%' is reserved" in rejected.stderr,
                        "legacy percent rejection used unrelated compiler error: "+expression)
    receipt={"kind":"llvm-source-i64-full-width-native-compiled-execution",
             "source_corpus_git_blob":BLOB,"total_cases":len(manifest),
             "executed_cases":len(observed),"negative_cases":len(NEGATIVES),"skipped":0,
             "compiler_sha256":hashlib.sha256(compiler.read_bytes()).hexdigest(),
             "clang_sha256":hashlib.sha256(clang.read_bytes()).hexdigest(),
             "observed":observed}
    if args.report:
        args.report.write_text(json.dumps(receipt,sort_keys=True,indent=2)+"\n",encoding="utf-8")
    print(json.dumps(receipt,sort_keys=True))
    return 0

if __name__=="__main__":
    try:sys.exit(main())
    except (OSError,ValueError,RuntimeError,UnicodeError,subprocess.SubprocessError) as exc:
        print("LLVM full-width portable i64 execution DENIED: "+str(exc),file=sys.stderr)
        sys.exit(1)
