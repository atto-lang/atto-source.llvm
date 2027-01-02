#!/usr/bin/env python3
"""Check and execute actual Atto nominal source with the LLVM AOT backend.

The requested source graph is checked by the compiler, lowered independently
to LLVM IR, and linked as a native object with the selected runtime snapshot.
The source check path never emits or executes guest code.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
HOST = """#include <stdint.h>
extern int32_t oreslang_nominal_entry_v1(int64_t*);
int main(void) {
    int64_t value = -1;
    return oreslang_nominal_entry_v1(&value) == 0 ? (int)value : 1;
}
"""
STANDALONE_RUNTIME = (
    "NativeRecordRegion",
    "NativeIntArrayRegion",
    "NativeStringRegion",
    "NativeStringArrayCodec",
    "NativeStringSplit",
    "NativeRecordTextRetention",
    "NativeProcessValues",
)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def source_digest(path):
    # Match the compiler's POSIX no-follow admission when witnessing the
    # entry bytes. The adapter must not read a redirected source first.
    descriptor = os.open("/", os.O_RDONLY | os.O_DIRECTORY)
    try:
        components = path.parts[1:]
        for index, component in enumerate(components):
            if component in (".", ".."):
                raise SystemExit("source path traversal is unsupported")
            final = index == len(components) - 1
            flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC
            flags |= os.O_NONBLOCK if final else os.O_DIRECTORY
            following = os.open(component, flags, dir_fd=descriptor)
            os.close(descriptor)
            descriptor = following
        metadata = os.fstat(descriptor)
        if not stat.S_ISREG(metadata.st_mode) or metadata.st_size > 1024 * 1024:
            raise SystemExit("source must be a bounded regular file")
        hasher = hashlib.sha256()
        remaining = 1024 * 1024 + 1
        while remaining:
            block = os.read(descriptor, min(remaining, 65536))
            if not block:
                return hasher.hexdigest()
            hasher.update(block)
            remaining -= len(block)
        raise SystemExit("source exceeds 1 MiB limit")
    finally:
        os.close(descriptor)


def git_identity(root):
    def git(*args):
        return subprocess.check_output(
            ["git", "-C", str(root), *args], text=True
        ).strip()

    actual = Path(git("rev-parse", "--show-toplevel")).resolve()
    if actual != root.resolve():
        raise SystemExit(f"repository root required: {root}")
    return {
        "commit": git("rev-parse", "HEAD"),
        "tree": git("rev-parse", "HEAD^{tree}"),
        "dirty": bool(git("status", "--porcelain")),
    }


def run(command):
    subprocess.run([str(value) for value in command], check=True, stdout=sys.stderr)


def build_guest(runtime, target, ir, clang, cxx, sanitized, profile):
    target.mkdir(parents=True, exist_ok=True)
    llvm_ir = target / "guest.ll"
    llvm_ir.write_bytes(ir)
    obj = target / "guest.o"
    flags = ["-O2", "-g"]
    if sanitized:
        flags = ["-O1", "-g", "-fno-omit-frame-pointer", "-fsanitize=address,undefined"]
    run([clang, *flags, "-x", "ir", "-c", llvm_ir, "-o", obj])
    if profile in ("http", "cli"):
        link_script = runtime / ("scripts/build-native-source-http.sh" if profile == "http" else "scripts/build-native-source-cli.sh")
        if not link_script.is_file():
            raise SystemExit(f"native HTTP source linker unavailable: {link_script}")
        linked = target / "runtime"
        env = dict(os.environ, CLANG=clang, CXX=cxx, SANITIZE="1" if sanitized else "0")
        subprocess.run(["bash", str(link_script), str(obj), str(linked)],
                       check=True, stdout=sys.stderr, env=env)
        binary = linked / ("native-http-server" if profile == "http" else "native-cli")
        runtime_receipt = json.loads((linked / "build-receipt.json").read_text())
    else:
        native = runtime / "src/main/cpp/oreslang/runtime"
        host = target / "entry.c"
        host.write_text(HOST)
        sources = [native / (name + ".c") for name in STANDALONE_RUNTIME]
        binary = target / "native-guest"
        run([clang, *flags, "-std=c11", "-pthread", "-I", runtime / "src/main/cpp",
             host, obj, *sources, "-o", binary])
        runtime_receipt = {"runtime_files_sha256": {str(p.relative_to(runtime)): digest(p) for p in sources}}
    return binary, obj, runtime_receipt


def main():
    parser = argparse.ArgumentParser(
        description="LLVM AOT source server-profile replay adapter"
    )
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--check", action="store_true")
    modes.add_argument("--build-only", action="store_true", help="publish exact native executable path without running it")
    parser.add_argument("--platform", default="server", choices=["server", "cli"])
    parser.add_argument("--allow-net", choices=["127.0.0.1:0"])
    parser.add_argument("--allow-net-listen", action="append", default=[])
    parser.add_argument("--allow-net-connect", action="append", default=[])
    parser.add_argument("--allow-read", action="append", default=[])
    parser.add_argument("source", type=Path)
    parser.add_argument("guest_args", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    source = args.source.absolute()
    # Darwin's system temp aliases are symlinks at the filesystem root.
    # Normalize those known OS aliases only; preserve every subsequent
    # source path component for the compiler's no-follow admission.
    if sys.platform == "darwin":
        for alias in ("var", "tmp"):
            prefix = Path("/") / alias
            if source.is_relative_to(prefix) and prefix.is_symlink() and prefix.readlink() == Path("private") / alias:
                source = Path("/private") / alias / source.relative_to(prefix)
                break
    compiler_root = Path(os.environ.get("ATTO_LLVM_COMPILER_ROOT", ROOT)).resolve()
    compiler = Path(os.environ.get("ATTO_LLVM_NOMINAL_COMPILER", ROOT / "nominal-compiler/target/debug/atto-llvm")).resolve()
    if not compiler.is_file() or not os.access(compiler, os.X_OK):
        raise SystemExit(f"build or supply the LLVM nominal compiler: {compiler}")
    if args.check:
        # Production source-only semantic check. No native linker or runtime
        # is involved, including intentionally failing-at-runtime fixtures.
        run([compiler, "--check-nominal-source-v1", source])
        return

    compiler_revision = git_identity(compiler_root)
    runtime = Path(os.environ.get("ATTO_LLVM_SOURCE_RUNTIME", ROOT)).resolve()
    runtime_revision = git_identity(runtime)
    compiler_hash = digest(compiler)
    sanitized = os.environ.get("SANITIZE", "0") == "1"
    clang = os.environ.get("CLANG", "clang")
    cxx = os.environ.get("CXX", "clang++")
    clang_version = subprocess.check_output([clang, "--version"], text=True)
    cxx_version = subprocess.check_output([cxx, "--version"], text=True)
    cache = Path(os.environ.get("ATTO_LLVM_NOMINAL_CACHE",
                                Path(tempfile.gettempdir()) / "atto-llvm-nominal-replay")).resolve()
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="atto-llvm-ir-", dir=cache) as scratch:
        llvm_ir = Path(scratch) / "guest.ll"
        source_hash = source_digest(source)
        emit_args = [compiler, "--emit-nominal-llvm-v1", source, "-o", llvm_ir]
        if sanitized:
            emit_args.append("--sanitize-address")
        run(emit_args)
        if source_digest(source) != source_hash:
            raise SystemExit("source entry changed during compilation")
        ir = llvm_ir.read_bytes()
        ir_hash = hashlib.sha256(ir).hexdigest()
        exported = {
            "http": bool(re.search(rb"(?m)^define\b[^\n]*@oreslang_source_http_main_init\(", ir)),
            "cli": bool(re.search(rb"(?m)^define\b[^\n]*@oreslang_source_main_init\(", ir)),
            "standalone": bool(re.search(rb"(?m)^define\b[^\n]*@oreslang_nominal_entry_v1\(", ir)),
        }
        admitted = [kind for kind, present in exported.items() if present]
        if len(admitted) != 1:
            raise SystemExit("compiled source must export exactly one native entry ABI")
        profile = admitted[0]
        if profile == "cli" and args.platform != "cli":
            raise SystemExit("CLI source root requires --platform=cli")
        if args.allow_net_connect and profile != "http":
            raise SystemExit("outbound network grants apply to the native HTTP source root")
        if args.allow_net_listen and profile not in {"http", "cli"}:
            raise SystemExit("listen grants require a hosted native source root")
        if args.allow_read and profile != "cli":
            raise SystemExit("--allow-read applies to the native CLI source root")

        # Emit source IR freshly on every execution. Identical verified IR
        # from an exact compiler/runtime snapshot may reuse its linked binary.
        key_data = [compiler_revision["commit"], compiler_revision["tree"], compiler_hash,
                    runtime_revision["commit"], runtime_revision["tree"], ir_hash,
                    source_hash, clang_version, cxx_version, sanitized]
        clean = not compiler_revision["dirty"] and not runtime_revision["dirty"]
        if not clean:
            key_data.append(str(os.getpid()))
        key = hashlib.sha256(json.dumps(key_data).encode()).hexdigest()
        target = cache / key
        receipt_path = target / "build-receipt.json"
        locks = cache / ".locks"
        locks.mkdir(exist_ok=True)
        with (locks / (key + ".lock")).open("a+") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            binary = target / {"http": "runtime/native-http-server", "cli": "runtime/native-cli", "standalone": "native-guest"}[profile]
            reusable = False
            if clean and binary.is_file() and receipt_path.is_file():
                try:
                    prior = json.loads(receipt_path.read_text())
                except (OSError, ValueError):
                    prior = {}
                reusable = (prior.get("llvm_ir_sha256") == ir_hash and
                            prior.get("compiler_binary_sha256") == compiler_hash and
                            prior.get("binary_sha256") == digest(binary) and
                            prior.get("runtime_commit") == runtime_revision["commit"])
            if not reusable:
                binary, obj, runtime_receipt = build_guest(
                    runtime, target, ir, clang, cxx, sanitized, profile
                )
                if clean and (git_identity(compiler_root) != compiler_revision or
                              git_identity(runtime) != runtime_revision or digest(compiler) != compiler_hash):
                    raise SystemExit("compiler or runtime changed during native build")
                receipt = dict(runtime_receipt,
                    compiler_commit=compiler_revision["commit"],
                    compiler_tree=compiler_revision["tree"],
                    compiler_dirty=compiler_revision["dirty"],
                    compiler_binary_sha256=compiler_hash,
                    compiler_executable=str(compiler),
                    runtime_commit=runtime_revision["commit"],
                    runtime_tree=runtime_revision["tree"],
                    runtime_dirty=runtime_revision["dirty"],
                    source_entry=str(source),
                    source_entry_sha256=source_hash,
                    llvm_ir_sha256=ir_hash,
                    compiled_source_object_sha256=digest(obj),
                    binary_sha256=digest(binary),
                    native_binary=str(binary),
                    clang=clang_version.splitlines()[0],
                    cxx=cxx_version.splitlines()[0],
                    sanitized=sanitized,
                    guest_llvm_address_sanitizer=sanitized,
                    runtime_address_undefined_sanitizer=sanitized,
                    hosted=profile != "standalone",
                    source_entry_abi=profile,
                )
                receipt_path.write_text(json.dumps(receipt, indent=2) + "\n")
            print(f"ATTO_LLVM_NATIVE_BUILD_RECEIPT {receipt_path}", file=sys.stderr)
    if args.build_only:
        print(binary)
        return
    command = [str(binary)]
    if profile == "http":
        # The linked runtime provides the physical scheduler capacity. The
        # compiled root still owns listen, actual bound address, and routing.
        actors = os.environ.get("ATTO_SOURCE_HTTP_ACTORS", "256")
        carriers = os.environ.get("ATTO_ROOT_CARRIERS", os.environ.get("CARRIERS", "4"))
        command.extend(("0", actors, carriers))
        if args.allow_net:
            command.append(f"--allow-net={args.allow_net}")
        command.extend(f"--allow-net-listen={endpoint}" for endpoint in args.allow_net_listen)
        command.extend(f"--allow-net-connect={endpoint}" for endpoint in args.allow_net_connect)
    elif profile == "cli":
        carriers = os.environ.get("ATTO_ROOT_CARRIERS", os.environ.get("CARRIERS", "4"))
        command.extend(("--carriers", carriers))
        command.extend(f"--allow-net-listen={endpoint}" for endpoint in args.allow_net_listen)
        command.extend(f"--allow-read={path}" for path in args.allow_read)
        command.append("--")
        guest_args = args.guest_args
        if guest_args and guest_args[0] == "--":
            guest_args = guest_args[1:]
        command.extend(guest_args)
    elif args.guest_args:
        raise SystemExit("standalone nominal root has no process argument capability")
    os.execv(binary, command)


if __name__ == "__main__":
    try:
        main()
    except subprocess.CalledProcessError as failure:
        raise SystemExit(failure.returncode)
    except OSError as failure:
        raise SystemExit(str(failure))
