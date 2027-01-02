#!/usr/bin/env python3
"""Compile and execute both actual source failure profiles via a native adapter."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def run(command, **options):
    return subprocess.run(command,
                          env=dict(os.environ, ATTO_REQUIRE_EXPLICIT_SUPERVISOR="1",
                                   ATTO_WORKERS_MAX_CHILDREN="2") | options,
                          capture_output=True, timeout=120)


def verify_receipt(path):
    result = json.loads(path.read_text(encoding="utf-8"))
    assert result["root"] != result["workers"]
    assert result["root"]["domain"] == result["workers"]["domain"]
    assert result["workers_terminal_delivered"] is True
    rows = result["children"]
    assert len(rows) == 3
    assert len({(r["child"]["domain"], r["child"]["slot"], r["child"]["generation"])
                for r in rows}) == 3
    for row in rows:
        assert row["parent"] == result["workers"], row
        assert row["child"]["domain"] == result["workers"]["domain"], row
        assert row["physical_done"] and row["finalized"] and row["delivered"], row
    assert rows[0]["kind"] == "panic" and rows[0]["correlation"] > 0, rows[0]
    assert all(row["kind"] == "stopped" and row["correlation"] == 0 for row in rows[1:]), rows


def main(adapter):
    with tempfile.TemporaryDirectory(prefix="atto-worker-terminal-") as work:
        root = Path(work).resolve()
        for mode in ("stateless", "stateful"):
            built = run([*adapter, "--platform=cli", "--build-only", HERE / f"{mode}.atto"])
            assert built.returncode == 0, built.stderr.decode(errors="replace")
            binary = Path(built.stdout.decode().strip())
            assert binary.is_file(), binary
            for carriers in (1, 4):
                receipt = root / f"{mode}-{carriers}.json"
                result = run([binary, "--carriers", str(carriers), "--"],
                             ATTO_WORKERS_RECEIPT=str(receipt))
                assert (result.returncode, result.stdout, result.stderr) == (0, b"", b""), result
                verify_receipt(receipt)
            for quota in ("", "0", "01", "+2", "2 ", "129", "999999999999999999999999"):
                denied = run([binary, "--carriers", "1", "--"], ATTO_WORKERS_MAX_CHILDREN=quota)
                assert denied.returncode == 1 and not denied.stdout, denied
                assert b"E_SPAWN_POLICY" in denied.stderr, denied.stderr
            for strict in ("", "2", "yes"):
                denied = run([binary, "--carriers", "1", "--"], ATTO_REQUIRE_EXPLICIT_SUPERVISOR=strict)
                assert denied.returncode == 1 and not denied.stdout, denied
                assert b"E_SPAWN_POLICY" in denied.stderr, denied.stderr
            exclusive = root / f"{mode}-exclusive"
            exclusive.write_bytes(b"unchanged")
            denied = run([binary, "--carriers", "1", "--"], ATTO_WORKERS_RECEIPT=str(exclusive))
            assert denied.returncode == 1 and not denied.stdout, denied
            assert exclusive.read_bytes() == b"unchanged"
    print("NATIVE_WORKER_TERMINAL_PASS profiles=2 carriers=1,4 policy-denials=20")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: check.py adapter [adapter arguments]")
    main(sys.argv[1:])
