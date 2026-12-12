#!/usr/bin/env python3
"""Execute standalone frame arena tests and SMT controls; never claim full compiler CI."""
import ctypes
import ctypes.util
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TESTS = {
    'tests/actor_frame_arena_refinement.cpp': 'lifecycles=512 admission_races=128 retirement_races=128',
    'tests/actor_frame_arena_state_model.cpp': 'histories=59049 transitions=295245 accepted=99825 denied=195420',
}
MODELS = {
    'formal/actor-frame-range-refinement.smt2': ['unsat', 'sat', 'sat', 'sat', 'sat'],
    'formal/actor-frame-quota-induction.smt2': ['unsat', 'unsat', 'sat', 'sat', 'sat'],
}


def run(args, timeout=60):
    result = subprocess.run(args, cwd=ROOT, check=True, capture_output=True,
                            text=True, timeout=timeout)
    if result.stderr.strip():
        raise RuntimeError(f"unexpected stderr from {args[0]}: {result.stderr.strip()}")
    return result.stdout.strip()


def solve(path):
    if shutil.which('z3'):
        return run(['z3', '-T:30', str(path)]).splitlines()
    # Local environments may supply libz3 without its command-line executable.
    library = ctypes.util.find_library('z3')
    if not library:
        raise RuntimeError('Z3 is required; solver checks must never be skipped')
    z = ctypes.CDLL(library)
    z.Z3_mk_config.restype = ctypes.c_void_p
    z.Z3_mk_context.argtypes = [ctypes.c_void_p]
    z.Z3_mk_context.restype = ctypes.c_void_p
    z.Z3_del_config.argtypes = [ctypes.c_void_p]
    z.Z3_del_context.argtypes = [ctypes.c_void_p]
    z.Z3_eval_smtlib2_string.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    z.Z3_eval_smtlib2_string.restype = ctypes.c_char_p
    cfg = z.Z3_mk_config()
    ctx = z.Z3_mk_context(cfg)
    z.Z3_del_config(cfg)
    try:
        return z.Z3_eval_smtlib2_string(ctx, b'(set-option :timeout 30000)\n' + path.read_bytes()).decode().splitlines()
    finally:
        z.Z3_del_context(ctx)


def main():
    paths = ['src/main/cpp/oreslang/runtime/ActorFrameArena.hpp', *TESTS, *MODELS,
             'tests/run_actor_frame_qualification.py']
    for path in paths:
        data = (ROOT / path).read_bytes()
        sha = hashlib.sha1(f'blob {len(data)}\0'.encode() + data).hexdigest()
        print(f'QUALIFICATION_BLOB {sha} {path}', flush=True)
    with tempfile.TemporaryDirectory() as temp:
        for compiler in ['g++', 'clang++']:
            print(run([compiler, '--version']).splitlines()[0], flush=True)
            for i, (path, expected) in enumerate(TESTS.items()):
                exe = str(Path(temp) / f'{compiler}-{i}')
                run([compiler, '-std=c++17', '-O2', '-UNDEBUG', '-Wall', '-Wextra',
                     '-Werror', '-pedantic', '-fsanitize=undefined', '-fno-sanitize-recover=all',
                     '-pthread', '-Isrc/main/cpp', path, '-o', exe])
                actual = run([exe])
                if actual != expected:
                    raise RuntimeError((compiler, path, actual, expected))
                print(f'NATIVE_PASS {compiler} {actual}', flush=True)
    for path, expected in MODELS.items():
        actual = solve(ROOT / path)
        if actual != expected:
            raise RuntimeError((path, actual, expected))
        print(f'SMT_PASS {path} {" ".join(actual)}', flush=True)
    print('ACTOR_FRAME_QUALIFICATION_PASS native_builds=4 scenarios=1536 transitions=590490 smt=10')


if __name__ == '__main__':
    main()
