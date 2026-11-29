#!/usr/bin/env python3
"""Bounded source trace refinement for local checked sends, not a scheduler proof."""
import argparse
from itertools import product
from pathlib import Path
import subprocess as S
import tempfile

EVENTS = ('min', 'zero', 'max', 'read', 'close')
VALUES = {'min': -9223372036854775808, 'zero': 0, 'max': 9223372036854775807}
GUEST = 'define internal i64 @guest() {'
MAIN = 'define i32 @main() {'


def fixture(cap, events):
    q = []
    closed = False
    valid = True
    body = [f'val Channel<int> c = Channel.new<int>({cap});']
    observer = 'return 42;'
    for i, event in enumerate(events):
        if event in VALUES:
            v = VALUES[event]
            success = not closed and len(q) < cap
            if success:
                q.append(v)
            body.append(f'val s{i} = c.try_send({v});')
            ok, err = (42, 1) if success else (1, 42)
            observer = f'return match s{i} over on Ok() -> {ok} on Err(e) -> {err} end;'
        elif event == 'read':
            body.append(f'val r{i} = (c >>);')
            if q:
                v = q.pop(0)
                observer = f'return r{i}.unwrap().unwrap() == {v} ? 42 : 1;'
            elif closed:
                observer = f'return r{i}.unwrap().is_none() ? 42 : 1;'
            else:
                valid = False
                observer = 'return 42;'
        else:
            closed = True
            body.append('c.close();')
            observer = 'return 42;'
    return ('pub suspends fnc main(): int using io, suspend { ' + ' '.join(body)
            + ' ' + observer + ' }\n'), valid


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', type=Path, required=True)
    parser.add_argument('--verifier', choices=('llvm-tools', 'llvmlite'), default='llvm-tools')
    args = parser.parse_args()
    compiler = str(args.compiler.resolve(strict=True))
    with tempfile.TemporaryDirectory() as d:
        work = Path(d)
        src, ll, exe = work / 'guest.atto', work / 'guests.ll', work / 'guests'
        helpers = None
        guests = []
        rejected = total = 0
        for cap in range(1, 5):
            for length in range(1, 4):
                for events in product(EVENTS, repeat=length):
                    source, valid = fixture(cap, events)
                    src.write_text(source)
                    result = S.run([compiler, '--local-scalar-channel-ir-v1', str(src)],
                                   capture_output=True, timeout=10)
                    total += 1
                    if not valid:
                        assert result.returncode == 2 and not result.stdout and b'E_SCALAR_CHANNEL_PROFILE:' in result.stderr, (cap, events, result)
                        rejected += 1
                        continue
                    assert result.returncode == 0 and result.stdout and not result.stderr, (cap, events, result)
                    module = result.stdout.decode()
                    prefix, sep, suffix = module.partition(GUEST)
                    assert sep and MAIN in suffix
                    if helpers is None:
                        helpers = prefix
                    assert prefix == helpers, 'helper inventory changed within corpus'
                    body, sep, _ = suffix.partition(MAIN)
                    assert sep
                    guests.append(GUEST.replace('@guest', f'@guest{len(guests)}') + body)
        assert total == 620 and total == rejected + len(guests)
        # Preserve each compiler-produced guest body; use a separate native
        # driver only to call each function and compare its actual return.
        driver = [MAIN, 'entry:']
        for i in range(len(guests)):
            driver += [f'  %r{i} = call i64 @guest{i}()', f'  %ok{i} = icmp eq i64 %r{i}, 42',
                       f'  br i1 %ok{i}, label %next{i}, label %bad', f'next{i}:']
        driver += ['  ret i32 42', 'bad:', '  ret i32 1', '}']
        ll.write_text(helpers + '\n'.join(guests) + '\n'.join(driver) + '\n')
        if args.verifier == 'llvmlite':
            import llvmlite.binding as llvm
            llvm.parse_assembly(ll.read_text()).verify()
        else:
            S.run(['llvm-as', str(ll), '-o', str(work / 'guests.bc')], check=True, timeout=30)
            S.run(['opt', '-passes=verify', '-disable-output', str(work / 'guests.bc')], check=True, timeout=30)
        for opt in ('-O0', '-O2'):
            S.run(['clang', opt, '-Wno-override-module', str(ll), '-o', str(exe)], check=True, timeout=120)
            got = S.run([str(exe)], capture_output=True, timeout=30)
            assert (got.returncode, got.stdout, got.stderr) == (42, b'', b''), got
        print(f'SOURCE_TRACE_REFINEMENT_PASS histories={total} admitted={len(guests)} rejected={rejected} native_calls={2*len(guests)}')


if __name__ == '__main__':
    main()
