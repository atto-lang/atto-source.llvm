#!/usr/bin/env python3
"""Host-only wire validator checks; no compiler/guest claims."""
import hashlib, itertools, pathlib, struct, subprocess, sys, tempfile

header=b'ATTO-ONTOLOGY-FINITE/1\n'
base=header+b'C|a|N\nC|b|N\nR|edge|N|N\nR|reach|N|N\nF|edge|a|b\nQ|base|reach,?x,?y|edge,?x,?y\n'
cases=[(header,'COMPLETE'),(base,'COMPLETE'),(header+b'R|zero\nQ|z|zero\n','COMPLETE')]
for mask in range(512):
    wire=header+b'C|a|N\nC|b|N\nC|c|N\nR|e|N|N\nR|r|N|N\n'+b''.join(f'F|e|{"abc"[i//3]}|{"abc"[i%3]}\n'.encode() for i in range(9) if mask&(1<<i))+b'Q|b|r,?x,?y|e,?x,?y\nQ|t|r,?x,?z|r,?x,?y|e,?y,?z\n'
    cases.append((wire,'COMPLETE'))
for a,b in [(b'C|a|N',b'C|a|N\nC|a|Other'),(b'F|edge|a|b',b'F|edge|a|b\nF|edge|a|b'),(b'F|edge|a|b',b'F|edge|a|c'),(b'F|edge|a|b',b'F|edge|?x|b'),(b'reach,?x,?y',b'reach,?x,?z'),(b'N|N\nR|reach',b'N|Other\nR|reach'),(b'Q|base',b'Q|'),(b'C|a|N\nC|b|N',b'C|b|N\nC|a|N'),(b'\n',b'\r\n'),(b'FINITE/1',b'FINITE/2'),(b'C|a|N',b'C|a|N\n\n'),(b'C|a|N',b'C|\xff|N'),(b'C|a|N',b'C|\0|N'),(b'R|edge|N|N',b'R|edge|N|N\nR|edge|N|Other'),(b'Q|base|reach,?x,?y|edge,?x,?y',b'Q|base|reach,?x,?y|edge,?x,?y\nQ|base|reach,?x,?y|reach,?x,?y'),(b'C|a|N',b'C|a|N '),(b'F|edge|a|b',b'F'),(b'Q|base',b'Q|base|')]:
    cases.append((base.replace(a,b),'INVALID'))
cases += [(base[:-1],'INVALID'),(base+b'X|unknown\n','INVALID'),(b'', 'INVALID'),(b'x'*65537,'INDETERMINATE'),(header+b'C|a|N\n'*513,'INDETERMINATE'),(header+b'C|'+b'a'*1025+b'|N\n','INDETERMINATE'),(header+b'R|a|'+b'N|'*8+b'N\n','INDETERMINATE'),(header+b'R|a\nQ|r|a|'+b'a|'*8+b'a\n','INDETERMINATE')]

# Exhaust all two-type unary rule signatures and terms. Independent oracle:
# a well-typed rule has a type-respecting grounding, and every head variable
# occurs in the body. One declared constant per type makes grounding complete.
for sig in itertools.product(('A','B'), repeat=3):
    for terms in itertools.product(('a','b','?x','?y'), repeat=3):
        head, left, right = terms
        range_ok = not head.startswith('?') or head in (left,right)
        has_grounding = any(
            all({'a':'A','b':'B'}[env.get(term,term)] == ty for term,ty in zip(terms,sig))
            for x,y in itertools.product(('a','b'), repeat=2)
            for env in ({'?x':x,'?y':y},)
        )
        expected = 'COMPLETE' if range_ok and has_grounding else 'INVALID'
        wire = header + (f'C|a|A\nC|b|B\nR|h|{sig[0]}\nR|p|{sig[1]}\nR|q|{sig[2]}\nQ|r|h,{head}|p,{left}|q,{right}\n').encode()
        cases.append((wire,expected))

source = pathlib.Path(__file__).resolve().parent
# Vendored, byte-identical spec corpus; generator is pinned by Git blob and TSV digest.
raw = subprocess.check_output([sys.executable, str(source/'ontology_finite_ir_vectors.py')], timeout=10)
assert hashlib.sha256(raw).hexdigest() == 'aee5344ca2f4c155775ff6f7e8c28ecfdf4e4199cd8972d355e96a85958acd1e'
rows = raw.decode('ascii').splitlines()
assert len(rows) == 2588
names = set()
for row in rows:
    expected, name, hex_data = row.split('\t')
    assert expected in ('COMPLETE', 'INVALID', 'INDETERMINATE') and name not in names
    names.add(name)
    cases.append((bytes.fromhex(hex_data), expected))
with tempfile.TemporaryDirectory() as tmp:
    p = pathlib.Path(tmp)
    if sys.argv[1:] == ['java']:
        (p/'Batch.java').write_text('import java.io.*; public class Batch { public static void main(String[] a)throws Exception { var in=new DataInputStream(System.in); for(;;){int n;try{n=in.readInt();}catch(EOFException e){break;} System.out.println(OntologyFiniteIrV1.validate(in.readNBytes(n)));}}}\n')
        subprocess.run(['javac','-Xlint:all','-Werror','-d',tmp,str(source/'OntologyFiniteIrV1.java'),str(p/'Batch.java')],check=True)
        wire=b''.join(struct.pack('>I',len(b))+b for b,_ in cases)
        run=subprocess.run(['java','-cp',tmp,'Batch'],input=wire,capture_output=True,check=True,timeout=30)
        assert not run.stderr, run.stderr
        actual=run.stdout.decode().splitlines()
    elif sys.argv[1:] == ['native']:
        exe=p/'validator'
        subprocess.run(['g++','-std=c++17','-Wall','-Wextra','-Werror','-pedantic','-fsanitize=undefined','-fno-sanitize-recover=all','-O2',str(source/'ontology_finite_ir_v1.cpp'),'-o',str(exe)],check=True)
        actual=[]
        for b,_ in cases:
            run=subprocess.run([str(exe)],input=b,capture_output=True,check=True,timeout=5)
            assert not run.stderr,run.stderr
            actual.append(run.stdout.decode().strip())
    else:
        raise SystemExit('choose java or native')
    assert len(actual)==len(cases)
    for i,((_,expected),status) in enumerate(zip(cases,actual)):
        assert expected==status,(i,expected,status)
    print(f'{len(cases)} host-only finite IR validation checks passed')
