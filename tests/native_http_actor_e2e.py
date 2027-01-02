#!/usr/bin/env python3
"""Black-box native TCP -> mailbox -> compiled actor -> response ownership test."""
import argparse
import asyncio
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
from native_http_startup import wait_for_listener

async def response(reader):
    raw = await asyncio.wait_for(reader.readuntil(b'\r\n\r\n'), 10)
    lines = raw.decode('ascii').split('\r\n')
    status = int(lines[0].split()[1])
    headers = dict(line.lower().split(': ', 1) for line in lines[1:] if line)
    body = await asyncio.wait_for(reader.readexactly(int(headers['content-length'])), 10)
    return status, headers, body

async def exercise(port, expected_actors=128):
    identities = set()
    async def client():
        reader, writer = await asyncio.open_connection('127.0.0.1', port)
        try:
            for _ in range(20):
                writer.write(b'GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n')
                await writer.drain()
                status, h, body = await response(reader)
                if (status != 200 or body != b'ok\n' or h.get('x-guest-aot') != '1'
                        or h.get('x-guest-target') != '/health'
                        or h.get('content-type') != 'text/plain; charset=utf-8'):
                    raise AssertionError((status, h, body))
                identities.add(h['x-actor-id'])
        finally:
            writer.close(); await writer.wait_closed()
    await asyncio.gather(*(client() for _ in range(100)))
    if len(identities) != expected_actors:
        raise AssertionError(('actors did not all receive requests', len(identities)))
    valid = [
        (b'GET /missing HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n', 404),
        (b'GET /health?view=post HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n', 404),
        (b'POST /health HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n', 405),
        (b'TARGET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n', 405),
    ]
    malformed = [
        b'GET /health HTTP/1.1\r\n\r\n',
        b'GET /health HTTP/1.1\r\nHost: x\r\nHost: y\r\n\r\n',
        b'GET /health HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n',
        b'GET /health HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\n\r\nxx',
        b'GET /health HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\nContent-Length: 0\r\n\r\n',
        b'GET /health HTTP/1.1\r\nHost : x\r\n\r\n',
        b'GET /health HTTP/1.0\r\nHost: x\r\n\r\n',
        b'GET /health HTTP/1.1\r\nHost: x\r\nX: ' + b'x'*8200 + b'\r\n\r\n',
    ]
    oversized = b'POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 8193\r\n\r\n'
    for request, expected in valid + [(request, 400) for request in malformed] + [(oversized, 413)]:
        reader, writer = await asyncio.open_connection('127.0.0.1', port)
        writer.write(request); await writer.drain()
        status, h, body = await response(reader)
        if status != expected or body != str(expected).encode()+b'\n':
            raise AssertionError((status, h, body))
        if expected in (404, 405) and h.get('x-guest-aot') != '1':
            raise AssertionError('valid 404/405 bypassed actor')
        if expected in (404, 405) and h.get('x-guest-target') != request.split(b' ', 2)[1].decode('ascii'):
            raise AssertionError('guest response header did not use the claimed request target')
        if expected in (400, 413) and 'x-guest-aot' in h:
            raise AssertionError('invalid framing was executed by guest')
        if await asyncio.wait_for(reader.read(), 10) != b'':
            raise AssertionError('connection not closed')
        writer.close(); await writer.wait_closed()
    # Header fragmentation and peer input half-close: response must still arrive.
    reader, writer = await asyncio.open_connection('127.0.0.1', port)
    for piece in (b'GET /health HTTP/1.1\r', b'\nHost: x\r\nConnection: close\r\n', b'\r\n'):
        writer.write(piece); await writer.drain(); await asyncio.sleep(.002)
    writer.write_eof()
    status, h, body = await response(reader)
    if status != 200 or h.get('x-guest-aot') != '1' or body != b'ok\n':
        raise AssertionError((status, h, body))
    writer.close(); await writer.wait_closed()

    # The actor sends nothing until the complete body has been admitted.
    # Split inside a UTF-8 character and reuse the connection across echoes.
    reader, writer = await asyncio.open_connection('127.0.0.1', port)
    for payload in ('é😀中\x00ok'.encode(), b'', b'x' * 8192):
        writer.write(f'POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: {len(payload)}\r\n\r\n'.encode())
        if payload:
            writer.write(payload[:1])
            await writer.drain()
            try:
                await asyncio.wait_for(reader.read(1), .05)
            except asyncio.TimeoutError:
                pass
            else:
                raise AssertionError('response began before the full request body arrived')
            writer.write(payload[1:])
        await writer.drain()
        status, headers, body = await response(reader)
        if status != 200 or headers.get('x-guest-target') != '/echo' or body != payload:
            raise AssertionError((status, headers, len(body), len(payload)))
    # The malformed body has a valid frame and is rejected at the guest's
    # body-text operation. The next request must use a fresh exchange.
    writer.write(b'POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n\xc0\xaf')
    await writer.drain()
    status, headers, body = await response(reader)
    if status != 400 or 'x-guest-aot' in headers or body != b'400\n':
        raise AssertionError((status, headers, body))
    writer.write(b'POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\nConnection: close\r\n\r\nnew')
    await writer.drain()
    status, headers, body = await response(reader)
    if status != 200 or headers.get('x-guest-aot') != '1' or body != b'new':
        raise AssertionError((status, headers, body))
    writer.close(); await writer.wait_closed()

    reader, writer = await asyncio.open_connection('127.0.0.1', port)
    writer.write(b'POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 3\r\n\r\nab')
    await writer.drain()
    writer.write_eof()
    status, headers, body = await response(reader)
    if status != 400 or 'x-guest-aot' in headers or body != b'400\n':
        raise AssertionError((status, headers, body))
    writer.close(); await writer.wait_closed()
    return 2006 + len(valid), len(malformed) + 2

async def exercise_terminal(port):
    async def client(index):
        reader, writer = await asyncio.open_connection('127.0.0.1', port)
        try:
            for sequence in range(10):
                payload = f'{index}:{sequence}'.encode()
                writer.write(b'POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: '
                             + str(len(payload)).encode() + b'\r\n\r\n' + payload)
                await writer.drain()
                status, headers, body = await response(reader)
                if status != 200 or headers.get('x-guest-aot') != '1' or body != payload:
                    raise AssertionError((status, headers, body))
        finally:
            writer.close()
            await writer.wait_closed()
    await asyncio.gather(*(client(i) for i in range(4)))
    return 40, 0

async def exercise_unary(port):
    # A single pooled incarnation repeatedly receives typed requests and
    # returns a distinct response to each correlated caller.
    accepted, _ = await exercise_terminal(port)
    reader, writer = await asyncio.open_connection('127.0.0.1', port)
    try:
        writer.write(b'POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\n\xc0\xaf')
        await writer.drain()
        status, headers, body = await response(reader)
        if status != 400 or 'x-guest-aot' in headers or body != b'400\n':
            raise AssertionError((status, headers, body))
        payload = 'unary:é😀'.encode()
        writer.write(b'POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: '
                     + str(len(payload)).encode() + b'\r\nConnection: close\r\n\r\n' + payload)
        await writer.drain()
        status, headers, body = await response(reader)
        if status != 200 or headers.get('x-guest-aot') != '1' or body != payload:
            raise AssertionError((status, headers, body))
    finally:
        writer.close()
        await writer.wait_closed()
    return accepted + 2, 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--server', type=Path, required=True)
    parser.add_argument('--carriers', type=int, choices=range(1, 65), default=4)
    parser.add_argument('--terminal', action='store_true', help='verify compiled terminal worker on repeatedly retired one-slot actor')
    parser.add_argument('--unary', action='store_true', help='verify typed unary responses from a reused incarnation')
    parser.add_argument('--receive-mode', choices=('serial', 'reentrant'), help='exercise one actor incarnation')
    parser.add_argument('--isolated', action='store_true', help='verify two isolated terminal workers on distinct private carriers')
    args = parser.parse_args()
    if args.isolated and not args.terminal:
        parser.error('--isolated requires --terminal')
    if args.unary and args.terminal:
        parser.error('--unary and --terminal are separate receive modes')
    if args.receive_mode and (args.terminal or args.unary):
        parser.error('--receive-mode requires an ordinary reusable actor')
    actor_count = 2 if args.isolated else 1 if args.terminal or args.unary or args.receive_mode else 128
    with tempfile.TemporaryFile(mode='w+') as log:
        process = subprocess.Popen([str(args.server.resolve()), '0', str(actor_count), str(args.carriers)], stdout=subprocess.PIPE, stderr=log, text=True)
        try:
            port = wait_for_listener(process)
            workload = exercise_unary if args.unary else exercise_terminal if args.terminal else lambda port: exercise(port, actor_count)
            accepted, malformed = asyncio.run(workload(port))
            process.send_signal(signal.SIGTERM)
            out, _ = process.communicate(timeout=20)
            log.seek(0); errors = log.read()
            if process.returncode != 0 or errors: raise AssertionError((process.returncode, errors))
            metrics = json.loads(out.strip())
            for key in ('accepted', 'completed'):
                if metrics[key] != accepted: raise AssertionError((key, metrics))
            invalid = 0 if args.terminal else 1
            if (metrics['invalid_body_text'] != invalid or metrics['response_await_ready'] != accepted - invalid
                    or metrics['guest_scheduler_completed'] != 2 * accepted - invalid or metrics['response_await_failed']):
                raise AssertionError(metrics)
            if metrics['bad_frames'] != malformed or metrics['transport_errors'] != 0 or metrics['actors_used'] != actor_count:
                raise AssertionError(metrics)
            if (metrics['shared_carriers'] != args.carriers
                    or metrics['scheduler_carriers'] != args.carriers + (actor_count if args.isolated else 0)
                    or metrics['isolated_domains'] != (actor_count if args.isolated else 0)
                    or metrics['isolated_carriers'] != metrics['isolated_domains'] or metrics['pending_io_watches']
                    or metrics['pending_timers'] or metrics['transport_io_turns'] <= 0 or metrics['transport_control_turns'] <= 0
                    or metrics['scheduler_completed'] != metrics['guest_scheduler_completed']
                        + metrics['transport_io_turns'] + metrics['transport_control_turns'] + metrics['transport_timer_turns'] + metrics['isolated_control_turns']):
                raise AssertionError(metrics)
            if args.receive_mode == 'serial':
                if metrics['receive_limit'] != 1 or metrics['peak_live_receives'] != 1:
                    raise AssertionError(metrics)
            elif args.receive_mode == 'reentrant':
                if not 1 < metrics['peak_live_receives'] <= metrics['receive_limit']:
                    raise AssertionError(metrics)
            if metrics['fresh_restarts'] != (accepted - actor_count if args.terminal else 0):
                raise AssertionError(metrics)
            unused = metrics['unused_isolated_reclaims']
            if not 0 <= unused <= (actor_count if args.isolated else 0):
                raise AssertionError(metrics)
            expected_private_turns = metrics['fresh_restarts'] + unused if args.isolated else 0
            if metrics['isolated_control_turns'] != expected_private_turns:
                raise AssertionError(metrics)
            print('PASS compiled native HTTP actor ownership:', json.dumps(metrics, sort_keys=True))
        finally:
            if process.poll() is None: process.kill(); process.wait()

if __name__ == '__main__': main()
