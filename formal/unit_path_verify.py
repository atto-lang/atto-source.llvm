"""Verify actual native logical-unit results, including under python -O."""
import json
import subprocess
import sys
import unicodedata


def accepted(raw):
    try:
        s = raw.decode('utf-8', 'strict')
    except UnicodeDecodeError:
        return False
    return (bool(s) and all(x not in ('', '.', '..') for x in s.split('/'))
            and all(unicodedata.category(c) != 'Cc' and c not in ':\\' for c in s))


def expected_rows():
    scalar = bytes(ord('1') if accepted(b'src/x' + chr(c).encode('utf-8', 'surrogatepass') + b'x.atto')
                   else ord('0') for c in range(0x110000))
    pairs = bytes(ord('1') if accepted(b'src/x' + bytes((a, b)) + b'x.atto')
                  else ord('0') for a in range(256) for b in range(256))
    return scalar, pairs


JSON_VALUES = ['src/日本.atto', 'src/π.atto', 'src/"quote".atto', 'src/space name.atto']


def verify(out, expected):
    rows = out.splitlines()
    if len(rows) != 6:
        raise ValueError('expected exactly six native output rows')
    if rows[0] != expected[0]:
        raise ValueError('Unicode scalar result mismatch')
    if rows[1] != expected[1]:
        raise ValueError('two-byte result mismatch')
    if [json.loads(row) for row in rows[2:]] != JSON_VALUES:
        raise ValueError('JSON unit round-trip mismatch')


def negative_controls(expected):
    scalar, pairs = expected
    encoded = [json.dumps(s, ensure_ascii=False).encode('utf-8') for s in JSON_VALUES]
    rows = [scalar, pairs, *encoded]
    def flip(bits):
        return (b'0' if bits[0] == ord('1') else b'1') + bits[1:]
    bad = [
        [],
        rows[:-1],
        rows + [b''],
        [flip(scalar), *rows[1:]],
        [scalar, flip(pairs), *rows[2:]],
        [scalar, pairs, b'{}', *rows[3:]],
        [scalar, pairs, b'{', *rows[3:]],
    ]
    verify(b'\n'.join(rows) + b'\n', expected)
    for variant in bad:
        try:
            verify(b'\n'.join(variant) + b'\n', expected)
        except ValueError:
            continue
        raise RuntimeError('native output mutation was accepted')
    return len(bad)


def main():
    if len(sys.argv) < 2:
        raise SystemExit('usage: unit_path_verify.py NATIVE_ORACLE [NATIVE_ORACLE ...]')
    expected = expected_rows()
    controls = negative_controls(expected)
    for binary in sys.argv[1:]:
        out = subprocess.check_output([binary], timeout=90)
        verify(out, expected)
        print(binary, '1114112 scalar candidates + 65536 two-byte sequences + 4 JSON round trips + 9 boundary cases passed')
    print(f'negative controls passed: {controls}')


if __name__ == '__main__':
    main()
