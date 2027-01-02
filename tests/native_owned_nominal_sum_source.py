#!/usr/bin/env python3
"""Execute affine nominal Option/Result source, including linked package identity."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

OWNER = "define class Owner as pub val Array<int> values; end\n"
OPTION = OWNER + """fnc make(bool selected):Option<Owner> {
  if !selected do return None; fi
  val Array<int> values=new Array<int>(); values.add(42);
  return Some(new Owner(take! values));
}
"""
RESULT = OWNER + """fnc make(bool selected):Result<Owner,String> {
  if !selected do return Err("absent"); fi
  val Array<int> values=new Array<int>(); values.add(42);
  return Ok(new Owner(take! values));
}
"""
POSITIVE = {
    "option-owner": OPTION + """pub fnc main():int {
        val Option<Owner> no=make(false);
        val Option<Owner> yes=make(true);
        val bool present=yes.is_some();
        val Owner owner=yes.unwrap();
        if no.is_none() && present do return owner.values.get(0); fi
        return 1;
    }""",
    "inferred-result-owner": RESULT + """pub fnc main():int {
        val Result<Owner,String> no=make(false);
        val result=make(true);
        val bool present=result.is_ok();
        val owner=result.unwrap();
        if no.is_err() && present do return owner.values.get(0); fi
        return 1;
    }""",
    "inferred-sum-move": OWNER + """pub fnc main():int {
        val Array<int> values=new Array<int>();
        values.add(42);
        val result=Some(new Owner(take! values));
        val moved=take! result;
        val owner=moved.unwrap();
        return owner.values.get(0);
    }""",
    "unused-success-terminal-drop": OPTION + """pub fnc main():int {
        val owner_sum=make(true);
        if owner_sum.is_some() do return 42; fi
        return 0;
    }""",
    "temporary-query-drop": OPTION + """pub fnc main():int {
        if make(true).is_some() do return 42; fi
        return 0;
    }""",
    "fixed-field-owner": """define class Leaf as pub val int value; end
        fnc make():Option<Leaf> {return Some(new Leaf(42));}
        pub fnc main():int {val owner=make().unwrap(); return owner.value;}
    """,
}
NEGATIVE = {
    "double-consume": OPTION + """pub fnc main():int {
        val yes=make(true);
        val first=yes.unwrap();
        val second=yes.unwrap();
        return second.values.get(0);
    }""",
    "sum-implicit-alias": OPTION + """pub fnc main():int {
        val yes=make(true);
        val Option<Owner> alias=yes;
        return 42;
    }""",
    "query-after-owner-transfer": OPTION + """pub fnc main():int {
        val yes=make(true);
        val owner=yes.unwrap();
        if yes.is_some() do return 42; fi
        return 0;
    }""",
    "wrong-nominal-payload": OWNER + """define class Other as pub val int value; end
        fnc make():Option<Owner> {return Some(new Other(42));}
        pub fnc main():int {return 42;}
    """,
    "implicit-child-alias": OWNER + """fnc make():Option<Owner> {
        val Array<int> data=new Array<int>();
        return Some(new Owner(data));
    }
    pub fnc main():int {return 42;}""",
}

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", required=True)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    runtime = root / "src/main/cpp/oreslang/runtime"
    flags = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"] if args.sanitize else []
    env = os.environ.copy()
    if args.sanitize:
        env["ASAN_OPTIONS"] = "detect_leaks=" + ("1" if os.uname().sysname == "Linux" else "0")
        env["UBSAN_OPTIONS"] = "halt_on_error=1"
    with tempfile.TemporaryDirectory(prefix="atto-owned-nominal-sum-") as directory:
        work = Path(directory)
        lib = work / "lib.atto"
        lib.write_text("define pub module Lib as\n" + OPTION.replace("define class", "pub define class", 1)
                       .replace("fnc make", "pub fnc make", 1) + "end\n")
        positive = dict(POSITIVE)
        positive["linked-nominal-sum"] = """import module Lib from "./lib.atto";
            pub fnc main():int {val owner=Lib.make(true).unwrap(); return owner.values.get(0);}
        """
        for name, source in {**positive, **NEGATIVE}.items():
            guest = work / (name + ".atto")
            guest.write_text(source)
            compiled = subprocess.run([args.compiler, str(guest)], capture_output=True, text=True, timeout=45)
            if name in NEGATIVE:
                assert compiled.returncode and not compiled.stdout.strip(), (name, compiled)
                print("PASS rejection", name)
                continue
            assert compiled.returncode == 0 and compiled.stdout.strip(), (name, compiled.stderr)
            ir = work / (name + ".ll")
            ir.write_text(compiled.stdout)
            for opt in ("-O0", "-O2"):
                executable = work / (name + opt)
                subprocess.run([args.clang, opt, *flags, "-I", str(root / "src/main/cpp"),
                    str(ir), str(runtime / "NativeIntArrayRegion.c"), str(runtime / "NativeRecordRegion.c"),
                    str(runtime / "NativeOwnedNominalSum.c"), str(runtime / "NativeStringRegion.c"),
                    "-o", str(executable)], check=True, timeout=45)
                executed = subprocess.run([str(executable)], capture_output=True, env=env, timeout=15)
                assert executed.returncode == 42 and not executed.stdout and not executed.stderr, (name, opt, executed)
            print("PASS native", name)
if __name__ == "__main__":
    main()
