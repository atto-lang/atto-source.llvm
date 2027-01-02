#!/usr/bin/env python3
"""Native quota/trap, owned task result, cancellation and stage failure replay."""

import json
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def environment(receipt=None):
    env = dict(os.environ, ATTO_REQUIRE_EXPLICIT_SUPERVISOR="1", ATTO_WORKERS_MAX_CHILDREN="1")
    if receipt is not None:
        env["ATTO_WORKERS_RECEIPT"] = str(receipt)
    else:
        env.pop("ATTO_WORKERS_RECEIPT", None)
    return env


def verify_receipt(path, kinds):
    record = json.loads(path.read_text())
    assert record["workers_terminal_delivered"]
    rows = record["children"]
    assert sorted(row["kind"] for row in rows) == sorted(kinds), record
    assert len({(row["child"]["domain"], row["child"]["slot"], row["child"]["generation"])
                for row in rows}) == len(rows)
    for row in rows:
        assert row["parent"] == record["workers"]
        assert row["physical_done"] and row["finalized"] and row["delivered"], row
        assert (row["correlation"] > 0) == (row["kind"] == "panic"), row


def main(adapter):
    with tempfile.TemporaryDirectory(prefix="atto-worker-trap-") as work:
        root = Path(work).resolve()
        for mode in ("owned-result", "cancelled-result", "trapped-quota", "stage-failure", "process-cancel"):
            built = subprocess.run([*adapter, "--platform=cli", "--build-only", HERE / f"{mode}.atto"],
                                   env=environment(), capture_output=True, timeout=120)
            assert built.returncode == 0, built.stderr.decode(errors="replace")
            binary = Path(built.stdout.decode().strip())
            assert binary.is_file(), binary
            for carriers in (1, 4):
                command = [binary, "--carriers", str(carriers), "--"]
                if mode == "stage-failure":
                    for event, kind in (("throw", "stopped"), ("panic", "panic")):
                        receipt = root / f"{mode}-{event}-{carriers}.json"
                        result = subprocess.run(command, env=environment(receipt),
                                                input=(event + "\n").encode(), capture_output=True, timeout=20)
                        assert (result.returncode, result.stdout, result.stderr) == (0, b"", b""), result
                        verify_receipt(receipt, [kind])
                elif mode == "process-cancel":
                    receipt = root / f"{mode}-{carriers}.json"
                    with subprocess.Popen(command, env=environment(receipt), stdin=subprocess.PIPE,
                                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
                        try:
                            assert select.select([proc.stdout], [], [], 10)[0]
                            assert proc.stdout.readline() == b"ready\n"
                            proc.send_signal(signal.SIGTERM)
                            stdout, stderr = proc.communicate(timeout=10)
                            assert (proc.returncode, stdout, stderr) == (143, b"", b""), (proc.returncode, stdout, stderr)
                        finally:
                            if proc.poll() is None:
                                proc.kill()
                                proc.wait()
                    verify_receipt(receipt, ["cancelled"])
                else:
                    receipt = root / f"{mode}-{carriers}.json"
                    result = subprocess.run(command, env=environment(receipt), capture_output=True, timeout=20)
                    assert (result.returncode, result.stdout, result.stderr) == (0, b"", b""), result
                    verify_receipt(receipt, ["stopped", "stopped"])
    print("NATIVE_WORKER_TRAP_PASS ownership, cancellation, quota, stage throw/panic carriers=1,4")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: check.py adapter [adapter arguments]")
    main(sys.argv[1:])
