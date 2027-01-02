#!/usr/bin/env python3
"""Tests the exact output of native compiler's experimental wasm32 IR switch."""
import subprocess
import sys
from pathlib import Path

compiler = sys.argv[1]
source = sys.argv[2]
normal = subprocess.run([compiler, source], capture_output=True, text=True)
assert normal.returncode == 0, normal.stderr
assert 'target triple = "wasm32-unknown-unknown"' not in normal.stdout
wasm = subprocess.run([compiler, "--target=wasm32", source], capture_output=True, text=True)
assert wasm.returncode == 0, wasm.stderr
assert 'target triple = "wasm32-unknown-unknown"' in wasm.stdout
assert 'target datalayout = "e-m:e-p:32:32-i64:64-n32:64-S128"' in wasm.stdout
assert "define i64 @main" in wasm.stdout
for flag in ("--target=wasm32", "--does-not-exist"):
    invalid = subprocess.run([compiler, flag, flag, source], capture_output=True, text=True)
    assert invalid.returncode != 0 and not invalid.stdout

# Hosted Linux cross targets are admitted; native_cross_target_matrix.rs covers them.
for target in ("x86_64-unknown-linux-gnu", "aarch64-unknown-linux-gnu",
               "i686-unknown-linux-gnu", "armv7-unknown-linux-gnueabihf"):
    cross = subprocess.run([compiler, "--target=" + target, source], capture_output=True, text=True)
    assert cross.returncode == 0, cross.stderr
    assert f'target triple = "{target}"' in cross.stdout

# Named target profiles do not authorize unimplemented native cross-target ABIs.
for target in ("riscv64-unknown-linux-gnu", "powerpc64le-unknown-linux-gnu"):
    rejected = subprocess.run([compiler, "--target=" + target, source], capture_output=True, text=True)
    assert rejected.returncode != 0 and not rejected.stdout
    assert "unknown target triple" in rejected.stderr

canonical = subprocess.run([compiler, "--target=wasm32-unknown-unknown", source],
                           capture_output=True, text=True)
assert canonical.returncode == 0, canonical.stderr
assert 'target triple = "wasm32-unknown-unknown"' in canonical.stdout

host = subprocess.run([compiler, "--target=host", source], capture_output=True, text=True)
assert host.returncode == 0 and host.stdout == normal.stdout, host.stderr
for flags in (["--cpu=generic"], ["--target=host", "--target=wasm32"],
              ["--target=wasm32", "--target=host"], ["--target="]):
    rejected = subprocess.run([compiler, *flags, source], capture_output=True, text=True)
    assert rejected.returncode != 0 and not rejected.stdout
print("wasm32 and host target admission, fail-closed profiles and CPU flags verified")
