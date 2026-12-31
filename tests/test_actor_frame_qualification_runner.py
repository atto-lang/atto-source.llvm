#!/usr/bin/env python3
"""Negative receipt controls for the qualification runner; no compiler claims."""
import contextlib
import importlib.util
import io
from pathlib import Path
import subprocess
import sys
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('gate', Path(__file__).with_name('run_actor_frame_qualification.py'))
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)

class QualificationControls(unittest.TestCase):
    def test_success(self):
        self.assertEqual(gate.run([sys.executable, '-c', 'print("ok")']), 'ok')

    def test_nonzero(self):
        with self.assertRaises(subprocess.CalledProcessError):
            gate.run([sys.executable, '-c', 'raise SystemExit(7)'])

    def test_stderr(self):
        with self.assertRaisesRegex(RuntimeError, 'unexpected stderr'):
            gate.run([sys.executable, '-c', 'import sys; print("ok"); print("diagnostic", file=sys.stderr)'])

    def test_timeout(self):
        with self.assertRaises(subprocess.TimeoutExpired):
            gate.run([sys.executable, '-c', 'import time; time.sleep(2)'], timeout=0.1)

    def check_gate_rejects(self, native=None, solver=None):
        def fake_run(args, timeout=60):
            if args[-1] == '--version':
                return 'mock compiler'
            if '-o' in args:
                return ''
            return native if native is not None else list(gate.TESTS.values())[int(args[0].rsplit('-', 1)[1])]
        def fake_solve(path):
            return solver if solver is not None else gate.MODELS[str(path.relative_to(gate.ROOT))]
        output = io.StringIO()
        with patch.object(gate, 'run', side_effect=fake_run), patch.object(gate, 'solve', side_effect=fake_solve), contextlib.redirect_stdout(output):
            with self.assertRaises(RuntimeError):
                gate.main()
        self.assertNotIn('ACTOR_FRAME_QUALIFICATION_PASS', output.getvalue())

    def test_wrong_native_count(self):
        self.check_gate_rejects(native='lifecycles=0 admission_races=0 retirement_races=0')

    def test_missing_native_receipt(self):
        self.check_gate_rejects(native='')

    def test_solver_unknown(self):
        self.check_gate_rejects(solver=['unknown'])

    def test_solver_truncated(self):
        self.check_gate_rejects(solver=['unsat'])

    def test_solver_wrong_result(self):
        self.check_gate_rejects(solver=['sat'] * 5)

    def test_missing_solver(self):
        with patch.object(gate.shutil, 'which', return_value=None), patch.object(gate.ctypes.util, 'find_library', return_value=None):
            with self.assertRaisesRegex(RuntimeError, 'Z3 is required'):
                gate.solve(Path('unused.smt2'))

if __name__ == '__main__':
    unittest.main()
