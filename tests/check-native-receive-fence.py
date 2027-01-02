#!/usr/bin/env python3
"""Actual native compiler rejection probes; not guest actor support."""
import pathlib
import subprocess
import sys
import tempfile

def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: check-native-receive-fence.py COMPILER")
    compiler = str(pathlib.Path(sys.argv[1]).resolve())
    probes = [
        ("", "receive"),
        ("", "mtd receive"),
        ("state { let int count = 0; }", "private abstract receive"),
        ("state { let int count = 0; }", "mtd receive"),
        ("state { let int count = 0; }", "pub mtd receive"),
        ("state { let int count = 0; }", "pub suspends mtd receive"),
        ("state { let int count = 0; }", "external mtd receive"),
    ]
    with tempfile.TemporaryDirectory() as d:
        for i, (fields, marker) in enumerate(probes):
            src = pathlib.Path(d) / f"ingress_{i}.atto"
            src.write_text(
                f"define actor Counter receives int as\n{fields}\n"
                f"{marker}(ActorMail<int> mail): void {{ return; }}\nend\n"
                "pub fnc main(): int { return 0; }\n", encoding="utf-8")
            p = subprocess.run([compiler, str(src)], capture_output=True, text=True, timeout=20)
            if (p.returncode <= 0 or p.stdout or
                not any(x in p.stderr for x in (
                    "NATIVE_ACTOR_INGRESS_UNSUPPORTED",
                    "native actor receive/private abstract slots unsupported"))):
                raise SystemExit(f"probe {i} failed: rc={p.returncode}, stdout={p.stdout!r}, stderr={p.stderr!r}")
    print("NATIVE_RECEIVE_FENCE_PASS cases=7 plain_receive=see_test-atto-receive-actormail-v1.sh")

if __name__ == "__main__":
    main()
