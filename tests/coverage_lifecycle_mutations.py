"""Compile and execute negative controls against the exact native census helper."""
from pathlib import Path
import resource
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / 'src/main/cpp/oreslang/runtime/NativeCoverageLifecycleV1.h'
TEST = ROOT / 'tests/coverage_lifecycle_v1_test.c'
MUTANTS = {
    'stale_generation': ('c->entries[token-1].generation != generation', '((void)generation, 0)'),
    'foreign_domain': ('domain != c->report.domain', '((void)domain, 0)'),
    'duplicate_receipt': ('c->entries[token-1].terminal || processed > accepted', 'processed > accepted'),
    'wrapping_sum': ('b > UINT64_MAX-a ? UINT64_MAX : a+b', 'a+b'),
    'early_export': (' || c->receipted != c->used', ''),
    'unfrozen_export': (' || !c->frozen', ''),
    'repeat_publication': ('if (c->published) return ORES_COVERAGE_PENDING_V1;', 'if (0) return ORES_COVERAGE_PENDING_V1;'),
    'ignore_poison': (' || c->failed || !c->used', ' || !c->used'),
    'broken_conservation': ('abandoned != accepted-processed', '0'),
}


def main():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    source = HEADER.read_text()
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        test = work / TEST.name
        test.write_text(TEST.read_text())
        for name, (old, new) in [('baseline', ('', '')), *MUTANTS.items()]:
            if old and source.count(old) != 1:
                raise RuntimeError(f'{name}: ambiguous mutation')
            (work / HEADER.name).write_text(source.replace(old, new, 1) if old else source)
            binary = work / 'test'
            subprocess.run(['gcc', '-std=c11', '-O0', '-Wall', '-Wextra', '-Werror',
                            str(test), '-o', str(binary)], check=True, timeout=30)
            result = subprocess.run([str(binary)], capture_output=True, timeout=20)
            expected = 0 if name == 'baseline' else -signal.SIGABRT
            if result.returncode != expected:
                raise RuntimeError((name, expected, result.returncode, result.stderr))
            print(name, result.returncode, flush=True)
    print(f'{len(MUTANTS)}/{len(MUTANTS)} compiled mutants detected', flush=True)


if __name__ == '__main__':
    main()
