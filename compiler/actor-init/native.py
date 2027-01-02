"""Exercise the installed backend's regular CLI, without the Node startup frontend."""

from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess
import os
import platform
import signal
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
TARGET = sys.argv[1]
EXE = {"c": "attoc-c", "llvm": "atto-llvm", "rs": "attoc"}[TARGET]
compiler = ROOT / "target/debug" / EXE
source = (HERE / "native.atto").read_text()
WRITE = "self.handle_state(critical-write |s| -> { s.total = data.seed - data.step; });"
READ = "stdio.print(self.handle_state(critical-read |s| -> s.total + mail.value));"


def run(*cmd):
    return subprocess.run(
        cmd, cwd=ROOT, check=True, stdout=subprocess.PIPE, timeout=300
    ).stdout


def build(src, work):
    path = work / "input.atto"
    path.write_text(src)
    output = work / {"c": "guest.c", "llvm": "guest.ll", "rs": "guest.wasm"}[TARGET]
    cmd = [compiler, path, "-o", output]
    if TARGET == "llvm":
        cmd.append("--emit-llvm")
    return cmd, output


def guest(src, supervised=False, fault=False):
    def execute(*command):
        if not fault:
            return run(*command)
        result = subprocess.run(command, cwd=ROOT, capture_output=True, timeout=30)
        if TARGET == "c":
            expected = result.returncode == 101 and b"PANIC:1" in result.stderr
        elif TARGET == "llvm":
            expected = result.returncode in (-signal.SIGILL, -signal.SIGTRAP)
        else:
            expected = result.returncode == 1 and b"integer overflow" in result.stderr
        if not expected:
            raise RuntimeError((command, result.returncode, result.stderr))

    host = ["--restart=16"] if supervised else []
    flags = ["-DATTO_ACTOR_RESTART_LIMIT=16"] if supervised else []
    with TemporaryDirectory() as t:
        work = Path(t).resolve()
        cmd, out = build(src, work)
        run(*cmd)
        if TARGET == "rs":
            if len(sys.argv) > 2:
                first = execute("node", sys.argv[2], out, *host)
                if first != execute(sys.executable, sys.argv[3], out, *host):
                    raise RuntimeError("host disagreement")
                return first
            return execute("node", HERE / "native-host.mjs", out, *host)
        binary = work / "app"
        if TARGET == "c":
            run(
                "clang",
                "-std=c11",
                "-DATTO_PORTABLE_CHECKED",
                "-Iruntime",
                *flags,
                out,
                "runtime/atto_rt.c",
                "-o",
                binary,
            )
        elif (
            not supervised
            and platform.system() == "Linux"
            and platform.machine() == "x86_64"
        ):
            run(compiler, work / "input.atto", "-o", binary)
        else:
            run(
                "clang",
                "-O2",
                "-pthread",
                *flags,
                out,
                "runtime/actor_runtime.c",
                "-o",
                binary,
            )
        return execute(binary)


os.environ["CARGO_PROFILE_DEV_DEBUG"] = "0"
run("cargo", "build", "--locked", "--bin", EXE)
if guest(source) != b"24442":
    raise RuntimeError("effects or snapshot mismatch")
computed = source.replace("val a =", "const ActorRef a =").replace(
    "data.seed - data.step", "(data.seed - data.step) * 2 + 1"
)
if guest(computed) != b"24485":
    raise RuntimeError("computed startup mismatch")
two = source.replace(
    "a.send(0);",
    "val b = spawn Worker() with { init { seed = 58; step = step; } }; a.send(0); b.send(0);",
)
if guest(two) not in [b"2444249", b"2444942"]:
    raise RuntimeError("sibling snapshots disagree")
# The first DATA mutates state. Each overflow discards only its own turn.
# The two marker calls must run once, even over sixteen fresh incarnations.
fault_pair = "a.send(9223372036854775807); a.send(2); "
mutable = source.replace(
    READ,
    "self.handle_state(critical-write |s| -> { s.total = s.total + mail.value; }); "
    "stdio.print(self.handle_state(critical-read |s| -> s.total));",
)


def replay(count):
    return mutable.replace("a.send(0);", "a.send(4); " + fault_pair * count)


expected = b"24446" + b"".join(str(46 + 2 * n).encode() for n in range(1, 17))
if guest(replay(16), True) != expected:
    raise RuntimeError("failed turn rewound committed actor state")

# A failed turn has already written two fields before the failing guard.
# Each actor must preserve its own commit, and the second actor uses another
# startup schema. The scheduler may interleave their independent outputs.
siblings = (HERE / "signed-siblings.atto").read_text()
trace = [int(v) for v in guest(siblings, True).splitlines()]
if [n for n in trace if n > 0] != [44, 46] or [n for n in trace if n <= 0] != [-42, -40]:
    raise RuntimeError(("signed sibling recovery", trace))

# Exercise the full schema width on both sides of the pthread ABI.
wide = source.replace(
    "int seed; int step;", " ".join(f"int x{i};" for i in range(256))
).replace("data.seed - data.step", "data.x255 - data.x0").replace(
    "step = mark(step); seed = mark(calculate(42));",
    " ".join(f"x{i} = {i};" for i in reversed(range(256))),
)
if guest(wide) != b"255":
    raise RuntimeError("lost startup slot at the 256-field boundary")

for src, supervised in [
    (replay(1), False),
    (replay(17), True),
    (source.replace("data.seed - data.step", "data.seed + 9223372036854775807"), True),
]:
    guest(src, supervised, fault=True)
bad = [
    ("state { let int total; }", "let int total;", "E_ACTOR_FIELD"),
    ("state { let int total; }", "val int total;", "E_ACTOR_FIELD"),
    ("step = mark(step);", "", "E_INIT_MISSING"),
    ("step = mark(step);", "extra = 1;", "E_INIT_UNKNOWN"),
    ("step = mark(step);", "seed = 1;", "E_SPAWN_OPTION_DUPLICATE"),
    ("int step;", "int seed;", "E_INIT_DUPLICATE"),
    ("int step;", "bool step;", "E_INIT_TYPE"),
    ("step = mark(step);", "step = true;", "E_INIT_TYPE"),
    ("const data", "let data", "E_INIT_TAKE"),
    ("take_init()", "take_init(1)", "E_INIT_TAKE"),
    ("data.step", "data.bad", "E_INIT_UNKNOWN"),
    (
        READ,
        "const again = self.take_init(); " + READ,
        "E_INIT_TAKE",
    ),
    (WRITE, "self.total = data.seed - data.step;", "E_SEALED"),
    (READ, "stdio.print(self.total + mail.value);", "E_SEALED"),
    (READ, "self.total = mail.value;", "E_SEALED"),
    (WRITE, WRITE.replace("write", "read"), "E_READONLY"),
    (READ, READ.replace("s.total + mail.value", "{ s.total = mail.value; }"), "E_READONLY"),
    (READ, READ.replace("s.total + mail.value", "s"), "E_ESCAPE"),
    (READ, READ.replace("s.total + mail.value", "mark(s.total)"), "E_UNSUPPORTED_CRITICAL"),
    (READ, READ.replace("s.total + mail.value", "self.total"), "E_SEALED"),
    (
        " with { init { step = mark(step); seed = mark(calculate(42)); } }",
        "",
        "E_INIT_MISSING",
    ),
]
for before, after, code in bad:
    with TemporaryDirectory() as t:
        if before not in source:
            raise RuntimeError(before)
        cmd, out = build(source.replace(before, after), Path(t).resolve())
        p = subprocess.run(cmd, cwd=ROOT, capture_output=True, timeout=10)
        if p.returncode != 1 or code.encode() not in p.stderr or out.exists():
            raise RuntimeError((before, code, p.returncode, p.stderr))
print(
    TARGET,
    "ordered dynamic startup, independent snapshots, 16 restarts, failure limits and",
    len(bad),
    "rejections passed",
)
