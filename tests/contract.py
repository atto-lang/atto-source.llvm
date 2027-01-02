#!/usr/bin/env python3
"""CTest harness: verify safe rejection, verified IR, and optional native execution.

All checks use explicit control flow. Python removes bare 'assert' statements
under -O / PYTHONOPTIMIZE; a release harness must never silently skip gates.
"""
import argparse
import hashlib
import pathlib
import re
import subprocess
import sys
import tempfile


class ContractFailure(Exception):
    """A required compiler, IR, linker, or executable property did not hold."""


def require(condition, detail):
    if not condition:
        raise ContractFailure(detail)


def ir_without_comments(source):
    """Remove LLVM IR comments without eating semicolons inside strings."""
    cleaned = []
    for line in source.splitlines():
        quoted = False
        escaped = False
        for pos, char in enumerate(line):
            if escaped:
                escaped = False
            elif quoted and char == "\\":
                escaped = True
            elif char == '"':
                quoted = not quoted
            elif char == ";" and not quoted:
                line = line[:pos]
                break
        cleaned.append(line)
    return "\n".join(cleaned)


def ir_function_definitions(source):
    """Select real LLVM function definitions, excluding globals and metadata.

    A --ir substring in @str = constant c"call i64 @foo" or a !dbg record
    must not impersonate executable lowering. Multiline headers, single-line
    definitions, quoted symbol names, and semicolons in IR strings are kept.
    Clang checks syntax separately when --verify-object or --run is used.
    """
    selected = []
    inside = False
    saw_open = False
    depth = 0
    for line in ir_without_comments(source).splitlines():
        if not inside:
            if not re.match(r"^[ \t]*define\b", line):
                continue
            inside = True
        selected.append(line)
        quoted = False
        escaped = False
        for char in line:
            if escaped:
                escaped = False
            elif quoted and char == "\\":
                escaped = True
            elif char == '"':
                quoted = not quoted
            elif not quoted and char == "{":
                depth += 1
                saw_open = True
            elif not quoted and char == "}":
                depth -= 1
        if saw_open and depth == 0:
            inside = False
            saw_open = False
    return "\n".join(selected)

def ir_evidence_text(source, expected):
    """Exclude LLVM quoted literals that can fake an instruction or symbol.

    Inline asm such as 'asm "# call i64 @add"' is valid, runnable IR but
    does not call @add. A quoted symbol like @"pick$arity0" is retained for
    single-token symbol expectations, never for instruction fragments.
    """
    preserve_quoted_names = not any(char.isspace() for char in expected)
    output = []
    for line in ir_function_definitions(source).splitlines():
        masked = []
        quoted = False
        escaped = False
        preserve = False
        for pos, char in enumerate(line):
            if not quoted and char == '"':
                quoted = True
                preserve = (preserve_quoted_names and pos > 0 and
                            line[pos - 1] in '@%')
                masked.append(char if preserve else ' ')
            elif quoted:
                if escaped:
                    escaped = False
                elif char == "\\":
                    escaped = True
                elif char == '"':
                    quoted = False
                masked.append(char if preserve else ' ')
            else:
                masked.append(char)
        output.append(''.join(masked))
    return "\n".join(output)

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--fixture", required=True)
    parser.add_argument("--fixture-git-blob")
    parser.add_argument("--ir")
    parser.add_argument("--diagnostic")
    parser.add_argument("--stdout", help="exact stdout of the compiled native guest")
    parser.add_argument("--parser-diagnostic", action="store_true")
    parser.add_argument("--run", type=int)
    parser.add_argument("--clang")
    # Native optimizer and sanitizer matrices require actual Clang execution.
    # Without --run they must fail, not yield a false-green compile-only gate.
    parser.add_argument("--opt-level", choices=("0", "1", "2", "3"))
    # Clang's -fsanitize at a pre-generated IR boundary can link sanitizer
    # runtimes without adding memory-access instrumentation. This is only an
    # executable toolchain/link smoke, never ASan/UBSan coverage evidence.
    parser.add_argument("--sanitizer-runtime-smoke", action="store_true")
    parser.add_argument("--target")
    parser.add_argument("--native-runtime")
    parser.add_argument("--experimental-owned-int", action="store_true")
    parser.add_argument("--no-native-abi", action="store_true")
    parser.add_argument("--no-main-link", action="store_true")
    parser.add_argument("--verify-object", action="store_true")
    args = parser.parse_args()
    # A rejected-source test must never silently skip other requested gates.
    if args.diagnostic is not None:
        require(bool(args.diagnostic), "--diagnostic requires nonempty text")
        require(args.run is None and args.ir is None and
                not args.no_native_abi and not args.no_main_link and
                not args.verify_object and args.native_runtime is None,
                "--diagnostic cannot be combined with positive test modes")
    require(not args.parser_diagnostic or bool(args.diagnostic),
            "--parser-diagnostic requires --diagnostic")
    if args.ir is not None:
        require(bool(args.ir), "--ir requires nonempty text")
    if args.run is not None:
        require(0 <= args.run <= 255,
                "--run requires an OS exit code in [0, 255]")
    require(not (args.no_main_link and args.run is not None),
            "--no-main-link cannot request successful execution")
    require(args.opt_level is None or (args.run is not None and bool(args.clang)),
            "--opt-level requires an executable --run and --clang")
    require(not args.sanitizer_runtime_smoke or (args.run is not None and bool(args.clang)),
            "--sanitizer-runtime-smoke requires an executable --run and --clang")
    require(args.stdout is None or args.run is not None, "--stdout requires --run")
    require(args.native_runtime is None or args.run is not None,
            "--native-runtime requires --run")
    require(not args.verify_object or bool(args.clang),
            "--verify-object requires --clang")
    if args.fixture_git_blob is not None:
        require(re.fullmatch(r"[0-9a-f]{40}", args.fixture_git_blob) is not None,
                "--fixture-git-blob requires lowercase 40-hex Git SHA-1")
        fixture_bytes = pathlib.Path(args.fixture).read_bytes()
        git_blob = hashlib.sha1(
            f"blob {len(fixture_bytes)}\0".encode("ascii") + fixture_bytes
        ).hexdigest()
        require(git_blob == args.fixture_git_blob,
                "fixture Git blob SHA mismatch")
    cmd = [args.compiler]
    if args.target:
        cmd.append("--target=" + args.target)
    if args.experimental_owned_int:
        cmd.append("--experimental-owned-int")
    cmd.append(args.fixture)
    compile_result = subprocess.run(
        cmd, capture_output=True, text=True, check=False, timeout=20
    )
    if args.diagnostic:
        require(compile_result.returncode == 1,
                f"invalid source must produce a compiler diagnostic (exit 1), got {compile_result.returncode}")
        require(args.diagnostic in compile_result.stderr,
                "expected compiler diagnostic was absent")
        # A wrapper crash, missing toolchain, or sanitizer failure can exit 1
        # and echo the sought-for diagnostic; that is not guest admission.
        diagnostic_lower = compile_result.stderr.casefold()
        infrastructure_markers = (
            "traceback (most recent call last)", "filenotfounderror",
            "command not found", "no such file or directory",
            "addresssanitizer", "undefinedbehaviorsanitizer",
            "segmentation fault", "runtime error: ",
        )
        require(not any(marker in diagnostic_lower for marker in infrastructure_markers),
                "infrastructure failure cannot certify compiler rejection")
        if args.parser_diagnostic:
            # The native frontend emits one bounded exception line. A matched
            # substring in a wrapper traceback or echoed source is not proof.
            # Main appends bounded, sanitized [file:]/[module:]/[namespace:]
            # context after the byte offset (llvmc safe-diagnostic contract).
            expected_line = (r"oreslang-llvmc: " + re.escape(args.diagnostic)
                             + r" at byte [0-9]+"
                             + r"(?: \[file: [^\]\n]{1,128}\])?"
                             + r"(?: \[module: [^\]\n]{1,128}\])?"
                             + r"(?: \[namespace: [^\]\n]{1,128}\])?\n")
            require(re.fullmatch(expected_line, compile_result.stderr) is not None,
                    "parser diagnostic did not match exact compiler error line")
        require(not compile_result.stdout, "compiler emitted stdout after rejection")
        return
    require(compile_result.returncode == 0,
            f"compiler failed with exit code {compile_result.returncode}")
    require(compile_result.stdout.startswith("; ModuleID"),
            "compiler output lacks an LLVM IR module header")
    require(not compile_result.stderr,
            "compiler emitted unexpected stderr")
    if args.ir:
        require(args.ir in ir_evidence_text(compile_result.stdout, args.ir),
                "expected executable LLVM IR was absent (comments do not count): " + args.ir)
    if args.no_native_abi:
        require("oreslang_owned_i64_region_" not in compile_result.stdout,
                "ordinary source unexpectedly references the experimental native heap ABI")
    # A textual IR substring is not proof of a valid compiler output. For
    # compile-only positive fixtures, assemble with real Clang and reject
    # invalid IR even when --ir or --no-native-abi otherwise matches.
    if args.verify_object:
        # Clang happily assembles a comment-only or declare-only module into
        # an object. A positive source fixture must emit at least one actual
        # function body; comments and forward declarations are not proof.
        executable_def = re.search(
            r"(?m)^[ \t]*define[ \t]+[^\n]*@",
            ir_without_comments(compile_result.stdout),
        )
        require(executable_def is not None,
                "positive LLVM IR contained no function definitions")
        with tempfile.TemporaryDirectory(prefix="oreslang-verify-object-") as directory:
            object_file = pathlib.Path(directory) / "guest.o"
            assembled = subprocess.run(
                [args.clang, "-x", "ir", "-", "-c", "-o", str(object_file)],
                input=compile_result.stdout, capture_output=True,
                text=True, check=False, timeout=30,
            )
            require(assembled.returncode == 0,
                    "positive LLVM IR failed object compilation")
            require(object_file.is_file() and object_file.stat().st_size > 0,
                    "Clang did not produce a nonempty native object")
    # Match a real IR *definition*, not a substring inside LLVM comments.
    # The Oreslang host wrapper must define a zero-argument i32 main.
    host_main = re.search(
        r"(?m)^[ \t]*define[ \t]+(?:[A-Za-z_][A-Za-z0-9_().]*[ \t]+)*"
        r"i32[ \t]+@main[ \t]*\([ \t]*\)",
        compile_result.stdout,
    )
    if args.no_main_link:
        require(args.run is None, "--no-main-link cannot request successful execution")
        require(bool(args.clang), "--no-main-link requires clang")
        require(host_main is None,
                "library-only source unexpectedly received a native OS entrypoint")
        with tempfile.TemporaryDirectory(prefix="oreslang-missing-main-") as directory:
            object_file = str(pathlib.Path(directory) / "guest.o")
            executable = str(pathlib.Path(directory) / "guest")
            # A failure to parse/compile bad LLVM IR is NOT proof that an
            # otherwise valid library lacks a process entry point.
            assembled = subprocess.run(
                [args.clang, "-x", "ir", "-", "-c", "-o", object_file],
                input=compile_result.stdout, capture_output=True,
                text=True, check=False, timeout=30,
            )
            require(assembled.returncode == 0,
                    "library-only LLVM IR failed object compilation")
            # Supplying a valid main must make the otherwise linkable library
            # succeed. Otherwise a diagnostic about a missing main can hide
            # *additional* unresolved library dependencies and pass falsely.
            # Assemble the stub independently so no extra source is injected
            # into the generated LLVM IR compilation.
            stub_object = str(pathlib.Path(directory) / "entrypoint.o")
            stub = subprocess.run(
                [args.clang, "-x", "c", "-", "-c", "-o", stub_object],
                input="int main(void) { return 0; }\n",
                capture_output=True, text=True, check=False, timeout=30,
            )
            require(stub.returncode == 0,
                    "main stub failed object compilation")
            control = subprocess.run(
                [args.clang, object_file, stub_object, "-o", executable],
                capture_output=True, text=True, check=False, timeout=30,
            )
            require(control.returncode == 0,
                    "library failed positive link with main stub")
            link = subprocess.run(
                [args.clang, object_file, "-o", executable],
                capture_output=True, text=True, check=False, timeout=30,
            )
            require(link.returncode != 0,
                    "source with no main() linked as a successful standalone process")
            # A substring like "-lmain" or "__libc_start_main" must never
            # make an unrelated linker failure count as a missing entry point.
            # Match main as the actual missing symbol, never as a mention
            # on a subsequent line in an otherwise unrelated linker error.
            missing_main = (
                re.search(
                    r"(?im)\b(?:undefined reference to|undefined symbol:|unresolved external symbol)"
                    r"\s+[^A-Za-z0-9_\s]?_?main\b", link.stderr,
                )
                or re.search(
                    r'(?im)^undefined symbols? for architecture [^\n:]+:\s*\n\s*"?_main\b',
                    link.stderr,
                )
                or re.search(
                    r"(?im)\b(?:entry point|entrypoint)\s+[^A-Za-z0-9_\s]?_?main\b",
                    link.stderr,
                )
            )
            require(missing_main is not None,
                    "library link failed without a missing-main diagnostic")
        return
    if args.run is None:
        return
    require(bool(args.clang), "--run requires a clang executable")
    require(host_main is not None,
            "native executable lacks an i32 main entrypoint wrapper")
    with tempfile.TemporaryDirectory(prefix="oreslang-llvm-test-") as directory:
        executable = str(pathlib.Path(directory) / "guest")
        clang_cmd = [args.clang]
        if args.opt_level is not None:
            clang_cmd.append("-O" + args.opt_level)
        if args.sanitizer_runtime_smoke:
            clang_cmd.extend(["-fsanitize=address,undefined",
                              "-fno-omit-frame-pointer"])
        clang_cmd.extend(["-x", "ir", "-"])
        if args.native_runtime:
            native_source = pathlib.Path(args.native_runtime)
            clang_cmd.extend(["-x", "c", str(native_source), "-std=c11",
                              "-I", str(native_source.parents[2])])
        clang_cmd.extend(["-o", executable])
        native = subprocess.run(
            clang_cmd, input=compile_result.stdout, capture_output=True,
            text=True, check=False, timeout=30
        )
        require(native.returncode == 0,
                f"native link failed with exit code {native.returncode}")
        result = subprocess.run(
            [executable], capture_output=True, text=True, check=False, timeout=10
        )
        require(result.returncode == args.run,
                f"native exit {result.returncode}, expected {args.run}")
        if args.stdout is not None:
            require(result.stdout == args.stdout,
                    f"native stdout {result.stdout!r}, expected {args.stdout!r}")


if __name__ == "__main__":
    try:
        main()
    except subprocess.TimeoutExpired:
        print("contract test failed: subprocess timed out", file=sys.stderr)
        sys.exit(1)
    except ContractFailure as error:
        print(f"contract test failed: {error}", file=sys.stderr)
        sys.exit(1)
    except OSError:
        # Filesystem and process-launch errors may contain absolute private
        # paths. Keep CI diagnostics bounded and non-sensitive.
        print("contract test failed: operating-system failure", file=sys.stderr)
        sys.exit(1)
