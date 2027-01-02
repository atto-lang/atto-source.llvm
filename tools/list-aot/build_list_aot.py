"""Compile a bounded Atto List<int> guest to a native Linux x86-64 binary.

Choose the native C++ frontend or the shared Java frontend at build time. LLVM 19
verifies and compiles the IR. The linker needs libc, no JVM or Atto runtime.
"""
import argparse
import ctypes as c
import ctypes.util
import os
from pathlib import Path
import platform
import subprocess
import tempfile


def emit_object(source, output):
    if platform.system() != "Linux" or platform.machine() != "x86_64":
        raise RuntimeError("this profile needs Linux x86-64")
    library = ctypes.util.find_library("LLVM-19")
    if not library:
        raise RuntimeError("missing LLVM 19 shared library")
    lib = c.CDLL(library)
    ptr, string, integer = c.c_void_p, c.c_char_p, c.c_int
    slot, message = c.POINTER(ptr), c.POINTER(string)

    def call(name, result, *args):
        function = getattr(lib, "LLVM" + name)
        function.argtypes = args
        function.restype = result
        return function

    error = string()

    def check(status):
        if status:
            raise RuntimeError((error.value or b"LLVM error").decode(errors="replace"))

    # Single-shot compiler process. No execution engine or JIT is initialized.
    for part in ("TargetInfo", "Target", "TargetMC", "AsmPrinter"):
        call("InitializeX86" + part, None)()
    context = call("ContextCreate", ptr)()
    buf, module, target = ptr(), ptr(), ptr()
    check(call("CreateMemoryBufferWithContentsOfFile", integer, string, slot, message)(
        os.fsencode(source), c.byref(buf), c.byref(error)))
    check(call("ParseIRInContext", integer, ptr, ptr, slot, message)(
        context, buf, c.byref(module), c.byref(error)))
    # LLVMReturnStatusAction
    check(call("VerifyModule", integer, ptr, integer, message)(
        module, 2, c.byref(error)))
    triple = call("GetDefaultTargetTriple", string)()
    check(call("GetTargetFromTriple", integer, string, slot, message)(
        triple, c.byref(target), c.byref(error)))
    # Default optimization, PIC, default code model.
    machine = call("CreateTargetMachine", ptr, ptr, string, string, string,
                   integer, integer, integer)(target, triple, b"generic", b"", 2, 2, 0)
    if not machine:
        raise RuntimeError("LLVM target machine unavailable")
    check(call("TargetMachineEmitToFile", integer, ptr, ptr, string, integer, message)(
        machine, module, os.fsencode(output), 1, c.byref(error)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--frontend", type=Path)
    mode.add_argument("--compiler-classes", type=Path)
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.source.suffix != ".atto" or not args.source.is_file():
        parser.error("expected an .atto file")
    if os.path.lexists(args.output):
        parser.error("output path already exists")
    with tempfile.TemporaryDirectory(dir=args.output.absolute().parent) as tmp:
        root = Path(tmp)
        if args.frontend:
            (root / "ir").mkdir()
            with (root / "ir/guest.ll").open("xb") as ir:
                subprocess.run([str(args.frontend.resolve()), str(args.source.resolve())],
                               stdout=ir, check=True)
        else:
            subprocess.run(["java", "--enable-preview", "-cp", str(args.compiler_classes.resolve()),
                            "dev.oreslang.parser.ListAot", str(args.source.resolve()), str(root / "ir")],
                           check=True)
        obj = root / "guest.o"
        emit_object(root / "ir/guest.ll", obj)
        subprocess.run(["cc", "-pie", str(obj), "-o", str(root / "guest")], check=True)
        # Atomic no-replace publication, even if a second build races us.
        os.link(root / "guest", args.output)


if __name__ == "__main__":
    main()
