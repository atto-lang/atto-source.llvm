#!/usr/bin/env python3
"""Actual native provider ABI test. The C guest is a test control, not an Atto compiler receipt."""
import os
import pathlib
import select
import sqlite3
import subprocess
import sys
import tempfile
import time
import threading

binary = pathlib.Path(sys.argv[1])
with tempfile.TemporaryDirectory() as fixture:
    root = pathlib.Path(fixture)
    db = root / "test.sqlite"
    with sqlite3.connect(db) as connection:
        connection.execute("CREATE TABLE probe(id TEXT PRIMARY KEY, value TEXT)")
        connection.execute("INSERT INTO probe VALUES('key', 'db-value')")
    for carriers, once in ((1, False), (4, False), (1, True), (4, True)):
        tail = root / f"tail-{carriers}-{once}.log"
        tail.write_bytes(b"older\nseed\npartial")
        args = [str(binary), f"--allow-read={db}", f"--allow-read={tail}", "--carriers", str(carriers), "--", str(db), str(tail)]
        if once:
            args.append("once")
        proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            assert select.select([proc.stderr], [], [], 5)[0], "source root did not seed"
            assert proc.stderr.readline() == b"ready\n"
            with tail.open("ab") as append:
                append.write(b"-tail\n")
            assert select.select([proc.stdout], [], [], 5)[0], "tail did not wake idle stdin select"
            assert proc.stdout.readline() == b"partial-tail\n"
            proc.stdin.write("caf\u00e9 \U0001f600\n\nlast".encode()); proc.stdin.close()
            proc.stdin = None
            output, errors = proc.communicate(timeout=10)
            assert (proc.returncode, output, errors) == (0, "caf\u00e9 \U0001f600\n\nlast\n".encode(), b""), (proc.returncode, output, errors)
            assert sqlite3.connect(db).execute("SELECT count(*) FROM probe").fetchone() == (1,)
        finally:
            if proc.poll() is None:
                proc.kill(); proc.wait()
        tail.write_bytes(b"seed\n")
        invalid = subprocess.run(args, input=b"\xff\n", capture_output=True, timeout=10)
        assert invalid.returncode == 9 and invalid.stdout == b"" and invalid.stderr == b"ready\n", (invalid.returncode, invalid.stdout, invalid.stderr)
        cancelled = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            assert select.select([cancelled.stderr], [], [], 5)[0]
            assert cancelled.stderr.readline() == b"ready\n"
            cancelled.terminate()
            cancelled.wait(timeout=5) # Keep stdin open until cancellation retires the pending read.
            output, errors = cancelled.stdout.read(), cancelled.stderr.read()
            cancelled.stdin.close()
            assert (cancelled.returncode, output, errors) == (143, b"", b""), (cancelled.returncode, output, errors)
        finally:
            if cancelled.poll() is None: cancelled.kill(); cancelled.wait()
        saturated = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            assert select.select([saturated.stderr], [], [], 5)[0]
            assert saturated.stderr.readline() == b"ready\n"
            payload = b"z" * 65500 + b"\n"
            def send():
                saturated.stdin.write(payload); saturated.stdin.close()
            writer = threading.Thread(target=send); writer.start()
            writer.join(timeout=5)
            assert not writer.is_alive(), "guest did not consume bounded input"
            saturated.stdin = None
            time.sleep(0.1) # Hold an unread output pipe across a real write park.
            output, errors = saturated.communicate(timeout=5)
            assert (saturated.returncode, output, errors) == (0, payload, b""), (saturated.returncode, len(output), errors)
        finally:
            if saturated.poll() is None: saturated.kill(); saturated.wait()
    print("NATIVE_SOURCE_CLI_ROOT_ABI_PASS carriers=1,4 real_plan_and_once_tail_select_utf8_sqlite=true")
