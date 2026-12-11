import contextlib
import io
import pathlib
import subprocess
import sys
import unittest
from unittest.mock import patch
import native_multi_actor_carrier_aot as driver

LEGACY = 'TWO_COMPILED_ACTORS_ONE_REAL_CARRIER_PASS'
RETIREMENT = 'COMPILED_SCALAR_GUEST_SPLIT_RETIREMENT_PASS'
ARGS = ['driver', '--compiler', 'compiler', '--clang', 'clang', '--clangxx', 'clang++', '--fast', 'fast', '--slow', 'slow', '--test', 'harness', '--source-root', 'source']

class DriverTests(unittest.TestCase):
    def execute(self, mode='pass'):
        calls = []
        def run(argv, **kwargs):
            calls.append(list(argv))
            self.assertTrue(kwargs['check'])
            self.assertEqual(kwargs['timeout'], 90)
            if argv[0] == 'compiler':
                out = '' if mode == 'no_ir' else 'define i32 @oreslang_rt_scalar_frame_step'
            elif argv[0] == 'clang':
                self.assertIn('-std=c11', argv)
                self.assertIn('source/oreslang/runtime/ActorOwnedI64Heap.c', argv)
                if mode == 'compile_fail':
                    raise subprocess.CalledProcessError(1, argv)
                pathlib.Path(argv[-1]).touch()
                out = ''
            elif argv[0] == 'clang++':
                self.assertIn('-std=c++17', argv)
                self.assertTrue(any(a.endswith('-heap.o') and pathlib.Path(a).exists() for a in argv))
                for name in ['slow','fast']:
                    ir = next(pathlib.Path(a) for a in argv if a.endswith(name+'.ll'))
                    self.assertIn('oreslang_rt_'+name+'_frame_step', ir.read_text())
                out = ''
            else:
                if mode == 'run_fail':
                    raise subprocess.CalledProcessError(1, argv)
                out = LEGACY+'\n'+RETIREMENT+'\n'
                if mode == 'missing': out = LEGACY+'\n'
                if mode == 'duplicate': out += RETIREMENT+'\n'
                if mode == 'substring': out = LEGACY+'\n'+RETIREMENT+'_NO\n'
            return subprocess.CompletedProcess(argv, 0, out, '')
        with patch.object(sys, 'argv', ARGS), patch.object(driver.subprocess,'run',side_effect=run), contextlib.redirect_stdout(io.StringIO()):
            driver.main()
        return calls
    def test_positive(self):
        c = self.execute()
        self.assertEqual(len(c),21)
        self.assertEqual(sum(x[0]=='clang' for x in c),2)
        self.assertEqual(sum(x[0]=='clang++' for x in c),2)
        self.assertEqual(sum(pathlib.Path(x[0]).name=='release' for x in c),12)
        self.assertEqual(sum(pathlib.Path(x[0]).name=='checked' for x in c),3)
    def test_missing_ir(self):
        with self.assertRaises(AssertionError): self.execute('no_ir')
    def test_missing_marker(self):
        with self.assertRaises(AssertionError): self.execute('missing')
    def test_duplicate_marker(self):
        with self.assertRaises(AssertionError): self.execute('duplicate')
    def test_substring_marker(self):
        with self.assertRaises(AssertionError): self.execute('substring')
    def test_failed_compilation(self):
        with self.assertRaises(subprocess.CalledProcessError): self.execute('compile_fail')
    def test_failed_execution(self):
        with self.assertRaises(subprocess.CalledProcessError): self.execute('run_fail')
    def test_optimized_mode_rejected(self):
        r = subprocess.run([sys.executable,'-O',driver.__file__,'--help'],capture_output=True,text=True)
        self.assertNotEqual(r.returncode,0)
        self.assertIn('forbids Python -O',r.stderr)

if __name__ == '__main__': unittest.main()
