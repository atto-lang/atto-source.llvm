#!/usr/bin/env python3
"""Real native descriptor admission census; structural fields remain unsupported."""
import argparse
from itertools import product
from pathlib import Path
import subprocess
import tempfile

SLOTS = tuple(product(('read', 'write'), range(3)))


def cases():
    for kind, spelling in product(('trait', 'interface'), ('as', 'braces')):
        for a, b in product(SLOTS, repeat=2):
            signatures = []
            for (name, arity), ret in zip((a, b), ('int', 'bool')):
                params = ', '.join(f'int p{i}' for i in range(arity))
                signatures.append(f'fnc {name}({params}): {ret};')
            body = '\n'.join(signatures)
            source = (f'declare {kind} MemberProbe as\n{body}\nend\n'
                      if spelling == 'as' else
                      f'declare {kind} MemberProbe {{\n{body}\n}}\n')
            yield (kind, spelling, a, b), source, a != b, 'TYPE_ONLY_DUPLICATE_MEMBER'
    # Fail closed even for distinct names: field lowering is not admitted yet.
    for kind, spelling, same, field_first in product(
            ('trait', 'interface'), ('as', 'braces'), (False, True), (False, True)):
        parts = ['read: int;' if same else 'value: int;', 'fnc read(): int;']
        if not field_first:
            parts.reverse()
        body = '\n'.join(parts)
        source = (f'declare {kind} MemberProbe as\n{body}\nend\n'
                  if spelling == 'as' else
                  f'declare {kind} MemberProbe {{\n{body}\n}}\n')
        yield (kind, spelling, same, field_first), source, False, None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--compiler')
    parser.add_argument('--inventory-only', action='store_true')
    args = parser.parse_args()
    rows = list(cases())
    assert len(rows) == 160
    assert sum(row[2] for row in rows) == 120
    assert sum(not row[2] and row[3] is not None for row in rows) == 24
    assert len({row[1] for row in rows}) == len(rows)
    if args.inventory_only:
        print('INVENTORY_ONLY: 160 unique cases; 120 positive, 24 duplicate slots, 16 unsupported fields')
        return
    if not args.compiler:
        parser.error('--compiler is required for native execution')
    compiler = str(Path(args.compiler).resolve(strict=True))
    with tempfile.TemporaryDirectory(prefix='atto-native-member-') as tmp:
        root = Path(tmp)
        for index, (label, declaration, admit, diagnostic) in enumerate(rows):
            case = root / str(index)
            case.mkdir()
            source = case / 'probe.atto'
            program = declaration + '\npub fnc main(): int { return 42; }\n'
            source.write_text(program, encoding='utf-8')
            result = subprocess.run([compiler, str(source)], cwd=case,
                                    capture_output=True, text=True, timeout=20)
            assert source.read_text(encoding='utf-8') == program, label
            assert list(case.iterdir()) == [source], (label, 'unexpected artifacts')
            if admit:
                assert result.returncode == 0 and result.stdout.startswith('; ModuleID'), (label, result.stderr)
                assert not result.stderr and '@MemberProbe' not in result.stdout, label
            else:
                assert result.returncode == 1 and not result.stdout.strip(), (label, result.returncode)
                assert result.stderr and (diagnostic is None or diagnostic in result.stderr), (label, result.stderr)
    print('PASS: native member census 160/160 (120 accepted, 40 rejected)')


if __name__ == '__main__':
    main()
