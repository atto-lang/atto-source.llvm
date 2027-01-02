#!/usr/bin/env python3
"""Build guest IR and C/C++ adapter together; execute over real TCP sockets."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile
p = argparse.ArgumentParser()
p.add_argument('--compiler', required=True)
p.add_argument('--clang', required=True)
p.add_argument('--cxx', required=True)
p.add_argument('--root', type=Path, required=True)
p.add_argument('--sanitize', action='store_true')
p.add_argument('--profile', choices=('pooled', 'terminal', 'isolated', 'unary', 'serial', 'reentrant', 'serial-timer', 'concurrent-timer'), default='pooled')
a = p.parse_args()
subprocess.run([sys.executable, '-B', str(a.root / 'tests/test_native_http_startup.py')], check=True, timeout=20)
with tempfile.TemporaryDirectory(prefix='ores-native-http-') as temporary:
    env = dict(os.environ, ORESLANG_LLVMC=str(Path(a.compiler).resolve()), CLANG=a.clang, CXX=a.cxx,
               SANITIZE='1' if a.sanitize else '0')
    worker = {'pooled': 'worker.atto', 'reentrant': 'worker.atto', 'serial': 'serial_worker.atto',
              'terminal': 'terminal_worker.atto', 'isolated': 'isolated_worker.atto',
              'unary': 'unary_worker.atto',
              'serial-timer': 'serial_timer_worker.atto',
              'concurrent-timer': 'concurrent_timer_worker.atto'}[a.profile]
    env['ORESLANG_HTTP_WORKER_SOURCE'] = str(a.root / 'examples/native-http' / worker)
    subprocess.run(['bash', str(a.root / 'scripts/build-native-http.sh'), temporary], env=env, check=True, timeout=90)
    if a.profile.endswith('-timer'):
        for carriers in (1, 4):
            subprocess.run([sys.executable, '-B', str(a.root / 'tests/native_http_timer_profiles.py'),
                '--server', str(Path(temporary) / 'native-http-server'),
                '--mode', a.profile.removesuffix('-timer'), '--carriers', str(carriers)], check=True, timeout=60)
        sys.exit(0)
    command = [sys.executable, '-B', str(a.root / 'tests/native_http_actor_e2e.py'),
               '--server', str(Path(temporary) / 'native-http-server')]
    if a.profile in ('serial', 'reentrant'):
        command += ['--receive-mode', a.profile]
    if a.profile in ('terminal', 'isolated'):
        command += ['--terminal']
    if a.profile == 'unary':
        command += ['--unary']
        # Compile failures must emit no IR. These cases exercise the typed
        # request/response boundary, including mixed explicit reply attempts.
        source = Path(env['ORESLANG_HTTP_WORKER_SOURCE']).read_text()
        cases = {
            'wrong-request': source.replace('ActorMail<HttpRequest>', 'ActorMail<String>'),
            'wrong-response': source.replace('): HttpResponse', '): void'),
            'explicit-claim': source.replace('val body = await mail.value.body_text();', 'val request = http.claim(mail.value);'),
            'explicit-reply': source.replace('return http.response', 'await mail.value.respond'),
            'missing-reply': source.replace('return http.response(200, "text/plain; charset=utf-8", body);', 'return;'),
            'payload-escape': source.replace('charset=utf-8", body)', 'charset=utf-8", mail.value)'),
            'double-reply': source.replace('return http.response(200, "text/plain; charset=utf-8", body);', 'return http.response(200, "text/plain", body); return http.response(200, "text/plain", body);'),
        }
        for name, guest in cases.items():
            path = Path(temporary) / (name + '.atto')
            path.write_text(guest)
            checked = subprocess.run([env['ORESLANG_LLVMC'], str(path)], capture_output=True, text=True, timeout=30)
            assert checked.returncode != 0 and not checked.stdout.strip(), (name, checked.stderr)
    if a.profile == 'isolated':
        command += ['--isolated']
    subprocess.run(command, check=True, timeout=60)
