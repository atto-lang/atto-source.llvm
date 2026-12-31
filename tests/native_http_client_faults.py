#!/usr/bin/env python3
"""Compiled HTTP guests must survive their clients and stop on time."""
import argparse
import http.client
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / "tests/fixtures/native-http-client-faults"


class Guest:
    def __init__(self, binary, carriers):
        self.process = subprocess.Popen([binary, "0", "16", str(carriers)], text=True,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        line = self.process.stdout.readline().strip()
        if not line.isdigit():
            self.process.kill()
            raise AssertionError((line, self.process.communicate()))
        self.port = int(line)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.kill()
        self.process.communicate()

    def request(self, path, body=None):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        connection.request("POST" if body is not None else "GET", path, body)
        response = connection.getresponse()
        result = response.status, response.read()
        connection.close()
        return result

    def open(self, path, receive_buffer=None):
        client = socket.socket()
        if receive_buffer:
            client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, receive_buffer)
        client.settimeout(10)
        client.connect(("127.0.0.1", self.port))
        client.sendall(f"GET {path} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
        return client

    def finish(self, code, output, limit):
        started = time.monotonic()
        out, err = self.process.communicate(timeout=20)
        elapsed = time.monotonic() - started
        assert (self.process.returncode, out) == (code, output), (self.process.returncode, out, err)
        assert elapsed < limit, elapsed


def reset(client):
    client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    client.close()


def client_resets(binary, carriers):
    with Guest(binary, carriers) as guest:
        for _ in range(8):
            client = guest.open("/large", 4096)
            assert client.recv(8).startswith(b"HTTP/1.1")
            reset(client)  # far more is unsent than the socket buffers hold
            assert guest.request("/ok") == (200, b"ok")
        for _ in range(32):
            reset(guest.open("/ok"))  # may arrive before the response is written
        assert guest.request("/ok") == (200, b"ok")
        assert guest.request("/text", "h\u00e9".encode())[0] == 200
        assert guest.request("/text", b"\xff\xfe")[0] == 400
        assert guest.request("/ok") == (200, b"ok")
        assert guest.request("/stop") == (200, b"ok")
        guest.finish(0, "served\n", 5)


def guest_fault_stops(binary, carriers):
    # An informational status is a mistake in the guest, so the server stops.
    with Guest(binary, carriers) as guest:
        assert guest.request("/early") == (500, b"500\n")
        out, err = guest.process.communicate(timeout=20)
        assert guest.process.returncode == 1 and "served" not in out, (guest.process.returncode, out, err)


def shutdown_aborts_slow_reader(binary, carriers):
    with Guest(binary, carriers) as guest:
        client = guest.open("/large", 4096)
        assert client.recv(8).startswith(b"HTTP/1.1")
        assert guest.request("/stop") == (200, b"ok")
        guest.finish(0, "served\n", 5)
        client.close()


def shutdown_leaves_stuck_handler(binary, carriers):
    with Guest(binary, carriers) as guest:
        client = guest.open("/work")
        time.sleep(0.2)
        assert guest.request("/stop") == (200, b"ok")
        guest.finish(0, "stopped\n", 5)
        assert client.recv(64) == b""
        client.close()


def shutdown_ends_lingering_actors(binary, carriers):
    # Their code has finished, so they must not count as active any more.
    with Guest(binary, carriers) as guest:
        for _ in range(3):
            assert guest.request("/ok") == (200, b"ok")
        client = guest.open("/silent")
        time.sleep(0.2)
        assert guest.request("/stop") == (200, b"ok")
        guest.finish(0, "0\n", 5)
        client.close()


def build(compiler, name, work):
    clang = os.environ.get("CLANG", "clang")
    ir, guest = work / f"{name}.ll", work / f"{name}.o"
    subprocess.run([compiler, "--emit-nominal-llvm-v1", FIXTURES / f"{name}.atto", "-o", ir], check=True)
    subprocess.run([clang, "-x", "ir", "-O1", "-c", ir, "-o", guest], check=True)
    subprocess.run(["bash", ROOT / "scripts/build-native-source-http.sh", guest, work / name],
                   check=True, stdout=subprocess.DEVNULL)
    return str(work / name / "native-http-server")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("compiler", type=Path, help="the nominal atto-llvm compiler")
    compiler = parser.parse_args().compiler.resolve()
    with tempfile.TemporaryDirectory() as directory:
        serve = build(compiler, "serve", Path(directory))
        stuck = build(compiler, "stuck-handler", Path(directory))
        linger = build(compiler, "lingering-actor", Path(directory))
        for carriers in (1, 4):
            shutdown_ends_lingering_actors(linger, carriers)
            client_resets(serve, carriers)
            guest_fault_stops(serve, carriers)
            shutdown_aborts_slow_reader(serve, carriers)
            shutdown_leaves_stuck_handler(stuck, carriers)
    print("NATIVE_HTTP_CLIENT_FAULTS_PASS")


if __name__ == "__main__":
    sys.exit(main())
