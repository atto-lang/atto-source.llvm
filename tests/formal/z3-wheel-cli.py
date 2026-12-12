#!/usr/bin/env python3
"""Minimal CLI adapter to the pinned Z3 Python wheel's actual solver library."""
import sys
from pathlib import Path
import z3
from z3.z3core import Z3_eval_smtlib2_string

if sys.argv[1:] == ["-version"]:
    print("Z3 version " + z3.get_version_string())
elif sys.argv[1:] == ["-in", "-smt2"]:
    with_input = sys.stdin.read()
    context = z3.Context()
    sys.stdout.write(Z3_eval_smtlib2_string(context.ref(), with_input))
else:
    raise SystemExit("unsupported solver arguments")
