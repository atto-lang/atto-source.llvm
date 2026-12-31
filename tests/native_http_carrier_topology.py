#!/usr/bin/env python3
"""Check independent carrier execution of a linked source HTTP guest.

CTest links tests/native_http_carrier_topology_guest.c and passes --fixture.
The same checks run against a compiled Spin mixed guest without that flag."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import http.client
import json
import os
from pathlib import Path
import select
import subprocess
import tempfile


NAMES = ('control', 'shared', 'isolated')
SETTINGS = tuple(f'ATTO_{name.upper()}_CARRIERS' for name in NAMES)
RECEIPT = 'ATTO_SCHEDULER_RECEIPT'


def configuration(counts, path):
    env = dict(os.environ)
    for key in (*SETTINGS, RECEIPT, 'ATTO_ROOT_CARRIERS'):
        env.pop(key, None)
    env.update(zip(SETTINGS, map(str, counts)))
    env[RECEIPT] = str(path)
    return env


def request(port, index):
    mode = 'isolated' if index % 2 else 'shared'
    body = f'mixed request {index} — café 😀\n'.encode() if index % 2 else None
    connection = http.client.HTTPConnection('127.0.0.1', port, timeout=15)
    try:
        connection.request('POST' if body else 'GET', '/echo' if body else '/hello', body)
        response = connection.getresponse()
        assert (response.status, response.getheader('X-Actor-Mode'), response.read()) == (
            200, mode, body or b'hello from shared actor')
    finally:
        connection.close()


def check_receipt(path, counts):
    receipt = json.loads(path.read_text())
    expected = dict(zip(NAMES, counts))
    assert receipt['topology'] == 'split-control-shared-coarse-isolated'
    assert receipt['configured'] == expected == receipt['started'] and receipt['drained']
    ids, os_ids, domains = set(), set(), set()
    for name, count in zip(NAMES, counts):
        pool = receipt['pools'][name]
        assert pool['domain'] not in domains
        domains.add(pool['domain'])
        assert pool['configured'] == pool['started'] == len(pool['carriers']) == count
        carrier_ids = set(pool['carrier_ids'])
        assert len(carrier_ids) == count and not (ids & carrier_ids)
        ids.update(carrier_ids)
        for carrier in pool['carriers']:
            if carrier['os_thread_id']:
                assert carrier['os_thread_id'] not in os_ids
                os_ids.add(carrier['os_thread_id'])
        assert pool['accepted'] == pool['completed'] + pool['abandoned']
        assert pool['pending_io'] == pool['pending_timers'] == 0
        assert 0 < pool['peak_running'] <= count
        assert pool['turns'] == sum(c['turns'] for c in pool['carriers'])
        if name == 'control':
            assert pool['io_polls'] + pool['io_parks'] > 0
        else:
            assert pool['data_turns'] == 8 and pool['wake_turns'] >= 8
    print(json.dumps({'configured': expected, 'result': 'PASS', 'drained': True}))


def check_guest(server, folder, counts, receipt=None):
    receipt = receipt or folder / ('receipt-' + '-'.join(map(str, counts)) + '.json')
    env = configuration(counts, receipt)
    command = [str(server), '0', '512', str(counts[0]), '--allow-net=127.0.0.1:0']
    with subprocess.Popen(command, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as proc:
        try:
            ready, _, _ = select.select([proc.stdout], [], [], 15)
            assert ready, 'source listener did not announce a port'
            port = int(proc.stdout.readline())
            assert 0 < port < 65536
            with ThreadPoolExecutor(max_workers=4) as executor:
                list(executor.map(lambda i: request(port, i), range(16)))
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=20)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        errors = proc.stderr.read()
        assert proc.returncode == 0, errors.decode(errors='replace')
        assert not errors
    check_receipt(receipt, counts)


def check_denials(server, folder):
    command = [str(server), '0', '512', '2', '--allow-net=127.0.0.1:0']
    path = folder / 'must-not-overwrite.json'
    for index, change in enumerate((
        {'ATTO_SHARED_CARRIERS': None}, {'ATTO_CONTROL_CARRIERS': '3'},
        {'ATTO_ISOLATED_CARRIERS': '0'}, {'ATTO_SHARED_CARRIERS': '64'},
        {'ATTO_ROOT_CARRIERS': '2'}, {RECEIPT: 'relative.json'},
        {RECEIPT: str(path)},
    )):
        test_path = folder / f'denied-{index}.json'
        env = configuration((2, 3, 4), test_path)
        for name, value in change.items():
            if value is None:
                env.pop(name)
            else:
                env[name] = value
        path.write_text('sentinel')
        result = subprocess.run(command, env=env, capture_output=True, timeout=5)
        assert result.returncode == 1 and not result.stdout and result.stderr
        assert path.read_text() == 'sentinel' and not test_path.exists()
    print('SPLIT_CARRIER_CONFIGURATION_DENIALS_PASS=7')


def check_failed_startup(server, folder):
    """The receipt path is claimed before startup completes; a failed startup
    must release it, so that the corrected launch can use the same path."""
    path = folder / 'retry.json'
    command = [str(server), '0', '512', '2', '--allow-net=127.0.0.1:0']
    env = configuration((2, 3, 4), path)
    env['ATTO_TEST_INVALID_ACTOR_INVENTORY'] = '1'
    result = subprocess.run(command, env=env, capture_output=True, timeout=5)
    assert result.returncode == 1 and not result.stdout
    assert b'invalid compiled HTTP actor descriptor' in result.stderr, result.stderr
    assert not path.exists(), 'failed startup left its receipt file behind'
    check_guest(server, folder, (2, 3, 4), path)
    print('SPLIT_CARRIER_FAILED_STARTUP_RETRY_PASS')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--server', type=Path, required=True)
    parser.add_argument('--fixture', action='store_true',
        help='server links native_http_carrier_topology_guest.c, which can fail its startup on request')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='source-carrier-topology-') as temporary:
        folder = Path(temporary)
        for counts in ((2, 3, 4), (5, 2, 3)):
            check_guest(args.server.resolve(), folder, counts)
        check_denials(args.server.resolve(), folder)
        if args.fixture:
            check_failed_startup(args.server.resolve(), folder)


if __name__ == '__main__':
    main()
