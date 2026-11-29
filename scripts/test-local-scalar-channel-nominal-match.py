#!/usr/bin/env python3
"""Restricted native Result/Option matching; no general error ABI claim."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import subprocess as S
import tempfile

PREFIX = 'pub suspends fnc main(): int using io, suspend { val Channel<int> c = Channel.new<int>(1); '
MODES = [('--local-scalar-channel-ir-v1', 'clang', '.ll'), ('--local-scalar-channel-v1', 'clang++', '.cpp')]


def cases():
    good = []
    for ok, err, some, none in [('Ok(o)', 'Err(e)', 'Some(x)', 'None'), ('is Ok<o>', 'is Err<e>', 'is Some<x>', 'is None')]:
        for value in (0, 42, -9223372036854775808, 9223372036854775807):
            base = f'c << {value}; c.close(); val r = (c >>); '
            inner = f'match o over on {some} -> x == {value} ? 42 : 1 on {none} -> 2 end'
            good += [base + f'return match r over on {ok} -> {inner} on {err} -> 3 end;', base + f'return match r over on {err} -> {{ return 3; }} on {ok} -> {{ return {inner}; }} end;']
        good += [f'c.close(); val r = (c >>); return match r over on {ok} -> match o over on {some} -> x on {none} -> 42 end on {err} -> 3 end;',
                 f'c << 42; c.close(); val r = (c >>); val e = (c >>); return match r over on {ok} -> match o over on {none} -> 3 on {some} -> x end on {err} -> 4 end;',
                 f'c << 0; c.close(); val r = (c >>); val e = (c >>); return match e over on {ok} -> match o over on {some} -> 1 on {none} -> 42 end on {err} -> 3 end;']
    for ok in ('Ok', 'Ok()', 'Ok(_)', 'is Ok', 'is Ok<_>'):
        for setup, yes, no in (('', 42, 1), ('c << 7; ', 1, 42), ('c.close(); ', 1, 42)):
            good.append(setup + f'val w = c.try_send(42); return match w over on {ok} -> {yes} on is Err<_> -> {no} end;')
    bad = ['on Ok(o) -> match o over on Some(x) -> x end on Err(e) -> 1 end',
           'on Ok(o) -> match o over on Some(x) -> x on is Some<y> -> 1 end on Err(e) -> 1 end',
           'on Ok(o) -> match o over on None -> 1 on is None -> 2 end on Err(e) -> 1 end',
           'on Ok(o) -> match wrong over on Some(x) -> x on None -> 1 end on Err(e) -> 1 end',
           'on Ok(_) -> match _ over on Some(x) -> x on None -> 1 end on Err(e) -> 1 end',
           'on Ok(o) -> match o over on Some(x) -> x on None -> x end on Err(e) -> 1 end',
           'on Ok(o) -> match o over on Some(_) -> _ on None -> 1 end on Err(e) -> 1 end',
           'on Ok(o) -> match o over on Some(x) -> x on None -> 1 end on Err(e) -> e end',
           'on Ok(o) -> match o over on is Some(x) -> x on None -> 1 end on Err(e) -> 1 end',
           'on Ok(o) -> match o over on Some<x> -> x on None -> 1 end on Err(e) -> 1 end',
           'on Ok(o) -> match o over on is Some<x,y> -> x on None -> 1 end on Err(e) -> 1 end',
           'on Ok(o) -> match o over on Some(x) -> x on None -> 1 end on Ok(p) -> 1 end',
           'on is Ok -> 42 on Err(e) -> 1 end', 'on is Ok<o> -> 42 on is Err<e> -> 1 on Err(f) -> 2 end']
    bad = ['c << 42; val r = (c >>); return match r over ' + b + ';' for b in bad]
    bad += ['val w = c.try_send(42); return match w over on is Ok<x> -> 42 on Err(e) -> 1 end;',
            'val w = c.try_send(42); return match w over on Ok(x) -> 42 on Err(e) -> 1 end;',
            'val w = c.try_send(42); return match w over on is Ok() -> 42 on Err(e) -> 1 end;']
    return good, bad


def main():
    if not __debug__:
        raise RuntimeError('assertions required')
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--compiler', type=Path, required=True)
    p.add_argument('--verifier', choices=('llvm-tools', 'llvmlite'), default='llvm-tools')
    args = p.parse_args()
    compiler = str(args.compiler.resolve(strict=True))
    good, bad = cases()

    def run_case(item):
        (mode, tool, suffix), source, positive = item
        with tempfile.TemporaryDirectory() as d:
            work = Path(d)
            src, emitted, exe = work/'guest.atto', work/('guest'+suffix), work/'guest'
            src.write_text(PREFIX + source + ' }\n')
            r = S.run([compiler, mode, str(src)], capture_output=True, timeout=10)
            if not positive:
                assert r.returncode == 2 and not r.stdout and b'E_SCALAR_CHANNEL_PROFILE:' in r.stderr, (source, r)
                return 0
            assert r.returncode == 0 and r.stdout and not r.stderr, (source, r)
            emitted.write_bytes(r.stdout)
            if suffix == '.ll':
                if args.verifier == 'llvmlite':
                    import llvmlite.binding as llvm
                    llvm.parse_assembly(r.stdout.decode()).verify()
                else:
                    S.run(['llvm-as', str(emitted), '-o', str(work/'guest.bc')], check=True, timeout=15)
                    S.run(['opt', '-passes=verify', '-disable-output', str(work/'guest.bc')], check=True, timeout=15)
            flags = ['-Wno-override-module'] if suffix == '.ll' else ['-std=c++17', '-Wall', '-Wextra', '-Werror']
            for opt in ('-O0', '-O2'):
                S.run([tool, opt, *flags, str(emitted), '-o', str(exe)], check=True, timeout=30)
                got = S.run([str(exe)], capture_output=True, timeout=10)
                assert (got.returncode, got.stdout, got.stderr) == (42, b'', b''), (source, mode, opt, got)
            return 2
    matrix = [(mode, source, positive) for mode in MODES for positive, group in ((True, good), (False, bad)) for source in group]
    with ThreadPoolExecutor(max_workers=4) as pool:
        count = sum(pool.map(run_case, matrix))
    assert (len(good), len(bad), count) == (37, 17, 148)
    print(f'NOMINAL_MATCH_GUEST_PASS fixtures={len(good)} executions={count} ir_modules={len(good)} negatives={2*len(bad)}')


if __name__ == '__main__':
    main()
