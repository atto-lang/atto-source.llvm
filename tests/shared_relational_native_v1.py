"""Exact shared scalar sources; explicit test-only import flattening.
Actual native compiler -> LLVM IR -> clang -> full-width guest observer.
Not evidence of canonical import linking or relational table ownership.
"""
import hashlib
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent / "fixtures/shared-relational-v1"
PINS = {
    "stdlib/core/query_bounds.atto": "63d1c659e49967777fc6ff0240699d4c6fabf578",
    "conformance/relational/query_bounds.atto": "2b65b253e6ab249231bde83584d955d17818a961",
    "stdlib/core/query_truth.atto": "f9259c61f9197140144c6b56bd97613ff06ae1af",
    "conformance/relational/query_truth.atto": "5c740cb9201571ee90139c2a7967cb8ff58208f0",
    "stdlib/core/query_range.atto": "fc7ba6d56993570295563d22d3ba428ed8447146",
    "conformance/relational/query_range.atto": "ce2d82cb1bf6a278bcf83b364215f7705983bb43"
}
CASES = [["query_bounds","query"],["query_truth","truth"],["query_range","ranges"]]

def load(path):
    data = (ROOT / path).read_bytes()
    digest = hashlib.sha1(f"blob {len(data)}\0".encode() + data).hexdigest()
    if digest != PINS[path]:
        raise RuntimeError("shared fixture drift: " + path)
    return data.decode("utf-8", errors="strict")

def run(args):
    r = subprocess.run(args, capture_output=True, text=True, timeout=60)
    if r.returncode != 0:
        raise RuntimeError(f"{args[0]} failed: {r.stderr[-2000:]}")
    return r.stdout

def main():
    compiler = str(pathlib.Path(sys.argv[1]).resolve())
    clang = sys.argv[2]
    with tempfile.TemporaryDirectory(prefix="atto-relational-") as tmp:
        w = pathlib.Path(tmp)
        observer = w / "observer.c"
        observer.write_text('#include <stdint.h>\n#include <inttypes.h>\n#include <stdio.h>\nextern int64_t __oreslang_guest_main(void);\nint main(void){printf("%" PRId64 "\\n",__oreslang_guest_main());return 0;}\n')
        for name, alias in CASES:
            path = f"stdlib/core/{name}.atto"
            core = load(path)
            entry = load(f"conformance/relational/{name}.atto")
            header = f'import module {alias} from "{path}";\n'
            if not entry.startswith(header) or "import" in entry[len(header):]:
                raise RuntimeError("unexpected fixture header")
            src = w / (name + ".atto")
            src.write_text(core + "\n" + entry[len(header):].replace(alias + ".", ""))
            ir = run([compiler, "--target=host", str(src)])
            if not re.search(r"^define\s+i64\s+@__oreslang_guest_main\(\)", ir, re.M):
                raise RuntimeError("missing full-width guest main")
            patched, n = re.subn(r"^define\s+i32\s+@main\(\)([^\n{]*)\{", r"define i32 @__atto_host_main_unused()\1{", ir, flags=re.M)
            if n != 1:
                raise RuntimeError("unexpected native wrapper")
            irpath = w / (name + ".ll")
            irpath.write_text(patched)
            for opt in ("-O0", "-O2"):
                obj, exe = w / "guest.o", w / "guest"
                run([clang, opt, "-c", "-x", "ir", str(irpath), "-o", str(obj)])
                run([clang, opt, str(observer), str(obj), "-o", str(exe)])
                if run([str(exe)]) != "0\n":
                    raise RuntimeError("relational guest returned nonzero")
                print(f"RELATIONAL_NATIVE_PASS {name} {opt}")
        core = load("stdlib/core/query_bounds.atto")
        for body in ("return query_row_valid(true,0);", "return query_row_valid(0);"):
            bad = w / "bad.atto"
            bad.write_text(core + "\npub fnc main() -> int { if " + body.removeprefix("return ").removesuffix(";") + " then return 1; fi return 0; }")
            r = subprocess.run([compiler, "--target=host", str(bad)], capture_output=True, timeout=60)
            if r.returncode <= 0 or r.stdout:
                raise RuntimeError("negative control did not reject without IR")
        print("RELATIONAL_NATIVE_PASS positive=6 negative=2")

if __name__ == "__main__":
    main()
