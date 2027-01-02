#!/usr/bin/env python3
"""Actual compiled stateful HTTP actor: one incarnation, timer WAKE and guarded state."""
import argparse
import asyncio
import json
from pathlib import Path
import signal
import subprocess
import tempfile

from native_http_actor_e2e import response
from native_http_startup import wait_for_listener


async def exercise(port, mode):
    async def client(index):
        reader, writer = await asyncio.open_connection('127.0.0.1', port)
        payload = f'request {index} — café 😀\n'.encode()
        try:
            writer.write(f'POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: {len(payload)}\r\n\r\n'.encode() + payload)
            await writer.drain()
            status, headers, body = await response(reader)
            assert (status, body, headers['x-actor-id'], headers['x-actor-mode']) == (200, payload, '1', mode)
            assert headers['content-type'] == 'text/plain; charset=utf-8'
            return int(headers['x-receive-sequence']), int(headers['x-receive-peak'])
        finally:
            writer.close()
            await writer.wait_closed()

    observations = await asyncio.gather(*(client(i) for i in range(8)))
    assert sorted(sequence for sequence, _ in observations) == list(range(1, 9)), observations
    peak = max(peak for _, peak in observations)
    assert peak == 1 if mode == 'serial' else 2 <= peak <= 8, observations
    return peak


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--server', required=True, type=Path)
    parser.add_argument('--mode', required=True, choices=('serial', 'concurrent'))
    parser.add_argument('--carriers', required=True, type=int, choices=(1, 4))
    args = parser.parse_args()
    with tempfile.TemporaryFile(mode='w+') as log:
        process = subprocess.Popen([str(args.server.resolve()), '0', '1', str(args.carriers)],
                                   stdout=subprocess.PIPE, stderr=log, text=True)
        try:
            peak = asyncio.run(exercise(wait_for_listener(process), args.mode))
            process.send_signal(signal.SIGTERM)
            out, _ = process.communicate(timeout=20)
            log.seek(0)
            assert process.returncode == 0 and not log.read()
            metrics = json.loads(out)
            assert metrics['accepted'] == metrics['completed'] == metrics['response_await_ready'] == 8
            assert metrics['guest_timer_turns'] == 8 and metrics['guest_scheduler_completed'] == 24
            assert metrics['actors_used'] == 1 and metrics['scheduler_carriers'] == args.carriers
            assert metrics['peak_live_receives'] >= peak
            assert metrics['receive_limit'] == 1 if args.mode == 'serial' else metrics['receive_limit'] > 1
            assert not any(metrics[key] for key in ('pending_timers', 'pending_io_watches', 'transport_errors',
                                                    'abandoned_receives', 'response_await_failed', 'guest_cleanup_turns'))
            assert metrics['scheduler_completed'] == (metrics['guest_scheduler_completed'] + metrics['transport_io_turns']
                + metrics['transport_control_turns'] + metrics['transport_timer_turns'])
            print(json.dumps({'result': 'PASS', 'mode': args.mode, 'guarded_peak': peak, 'metrics': metrics}, sort_keys=True))
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()


if __name__ == '__main__':
    main()
