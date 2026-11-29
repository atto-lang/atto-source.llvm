import json, subprocess, sys, unicodedata

def accepted(raw):
    try:
        s=raw.decode('utf-8', 'strict')
    except UnicodeDecodeError:
        return False
    return (6<=len(raw)<=512 and s.endswith('.atto') and all(x not in ('', '.', '..') for x in s.split('/'))
            and all(unicodedata.category(c)!='Cc' and c not in ':\\' for c in s))

for binary in sys.argv[1:]:
    out=subprocess.check_output([binary]).splitlines()
    expected=bytes(ord('1') if accepted(b'src/x'+chr(c).encode('utf-8','surrogatepass')+b'x.atto') else ord('0') for c in range(0x110000))
    assert out[0]==expected
    expected=bytes(ord('1') if accepted(b'src/x'+bytes((a,b))+b'x.atto') else ord('0') for a in range(256) for b in range(256))
    assert out[1]==expected
    assert [json.loads(l) for l in out[2:]]==['src/日本.atto','src/π.atto','src/"quote".atto','src/space name.atto']
    print(binary, '1114112 scalar candidates + 65536 two-byte sequences + 4 JSON round trips + 7 boundary cases passed')
