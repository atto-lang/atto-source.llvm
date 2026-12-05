#!/usr/bin/env python3
"""Restricted source try_send results and preservation, both native emitters."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess as S
import tempfile

PREFIX = 'pub suspends fnc main(): int using io, suspend { val Channel<int> c = Channel.new<int>(1); '
MODES = [('--local-scalar-channel-ir-v1', 'clang', '.ll'),
         ('--local-scalar-channel-v1', 'clang++', '.cpp')]
BINDERS = ['val s = ', 'val Result<void, IoError> s = ', 'val s: Result<void, IoError> = ']
SETUPS = [('ok', ''), ('full', 'c << 7; '), ('closed', 'c.close(); '),
          ('closed-full', 'c << 7; c.close(); ')]


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--compiler', required=True, type=Path)
    p.add_argument('--verifier', choices=('llvm-tools', 'llvmlite'), default='llvm-tools')
    args = p.parse_args()
    compiler = str(args.compiler.resolve(strict=True))
    positives = []
    for binder in BINDERS:
        for state, setup in SETUPS:
            ok, err = (42, 1) if state == 'ok' else (1, 42)
            base = setup + binder + 'c.try_send(-9223372036854775808); '
            positives.append(base + f'return match s over on Ok() -> {ok} on Err(problem) -> {err} end;')
            positives.append(base + f'return match s over on Err(problem) -> {{ return {err}; }} on Ok -> {{ return {ok}; }} end')
            if state == 'closed':
                positives.append(base + 'val r = (c >>); return r.unwrap().is_none() ? 42 : 1;')
            else:
                want = '-9223372036854775808' if state == 'ok' else '7'
                positives.append(base + f'val r = (c >>); return r.unwrap().unwrap() == {want} ? 42 : 1;')
    positives += [
        'val s = c.try_send(7); val r = (c >>); val t = c.try_send(42); val q = (c >>); return q.unwrap().unwrap();',
        'val s = c.try_send(0); c.close(); val r = (c >>); val t = c.try_send(42); val eof = (c >>); return eof.unwrap().is_none() ? 42 : 1;',
    ]
    negatives = [
        'c.try_send(42); return 42;',
        'val int s = c.try_send(42); return 42;',
        'val Result<Option<int>, IoError> s = c.try_send(42); return 42;',
        'val Result<void, IoError> s = (c >>); return 42;',
        'val s = c.try_send(42); return s;',
        'val s = c.try_send(42); return match s over on Ok() -> 42 end;',
        'val s = c.try_send(42); return match s over on Ok() -> 42 on Ok -> 1 end;',
        'val s = c.try_send(42); return match s over on Err(e) -> 42 on Err(f) -> 1 end;',
        'val s = c.try_send(42); return match s over on Ok(x) -> 42 on Err(e) -> 1 end;',
        'val s = c.try_send(42); return match s over on Ok() -> 42 on Err(e) -> e end;',
        'val s = c.try_send(42); return match s over on Ok() -> 42 on Err(e) -> 1 on Ok -> 42 end;',
        'val s = c.try_send(42); c << 7; return 42;',
        'c.close(); val s = c.try_send(42); c << 7; return 42;',
        'val s = c.try_send(42); val r = (c >>); val q = (c >>); return 42;',
    ]

    def run_case(item):
        (mode, tool, suffix), program, positive = item
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            src = work / 'guest.atto'
            src.write_text(PREFIX + program + ' }\n')
            r = S.run([compiler, mode, str(src)], capture_output=True, timeout=10)
            if not positive:
                assert r.returncode == 2 and not r.stdout and b'E_SCALAR_CHANNEL_PROFILE:' in r.stderr, (program, r)
                return 0
            assert r.returncode == 0 and r.stdout and not r.stderr, (program, r)
            emitted = work / ('guest' + suffix)
            emitted.write_bytes(r.stdout)
            if suffix == '.ll':
                if args.verifier == 'llvmlite':
                    import llvmlite.binding as llvm
                    llvm.parse_assembly(r.stdout.decode()).verify()
                else:
                    S.run(['llvm-as', str(emitted), '-o', str(work / 'guest.bc')], check=True, timeout=15)
                    S.run(['opt', '-passes=verify', '-disable-output', str(work / 'guest.bc')], check=True, timeout=15)
            exe = work / 'guest'
            flags = ['-Wno-override-module'] if suffix == '.ll' else ['-std=c++17', '-Wall', '-Wextra', '-Werror']
            for opt in ('-O0', '-O2'):
                S.run([tool, opt, *flags, str(emitted), '-o', str(exe)], check=True, timeout=30)
                got = S.run([str(exe)], capture_output=True, timeout=10)
                assert (got.returncode, got.stdout, got.stderr) == (42, b'', b''), (program, mode, opt, got)
            return 2

    cases = [(mode, program, positive) for mode in MODES
             for positive, programs in ((True, positives), (False, negatives)) for program in programs]
    with ThreadPoolExecutor(max_workers=4) as pool:
        count = sum(pool.map(run_case, cases))
    assert len(positives) == 38 and count == 152 and len(negatives) == 14
    print('CHECKED_TRY_SEND_GUEST_PASS executions=152 ir_modules=38 negatives=28 restricted=true')


if __name__ == '__main__':
    main()
