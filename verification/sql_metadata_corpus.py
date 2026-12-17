"""Deterministic portable SQL metadata corpus and host decoder comparison.

Usage: python sql_metadata_corpus.py --emit | decoder
       python sql_metadata_corpus.py --check ./decoder
No SQL is executed. Expected outcomes are independently constructed.
"""
import subprocess
import sys


def frame(fields):
    return b''.join(str(len(x)).encode('ascii')+b':'+x for x in fields)


def corpus():
    domain=b'atto.sql.checked-metadata.v1'
    valid=[]
    for kind in (b'INT',b'TEXT',b'BOOL',b'FLOAT'):
        for nullable in (b'0',b'1'):
            fields=[domain,'SELECT id FROM a WHERE name=\'é😀\''.encode(),b'0',b'1',b'p',kind,nullable,b'1',b'id',kind,nullable]
            valid.append(frame(fields))
    valid.extend([frame([domain,b'DELETE FROM a WHERE id = ?',b'1',b'1',b'id',b'INT',b'0',b'0']),frame([domain,b'Q',b'0',b'0',b'0'])])
    for data in valid:
        yield data,'ok '+data.hex()
        for n in range(len(data)):
            yield data[:n],'reject'
        yield data+b'!','reject'
    for bad in (b'\x00',b'\x80',b'\xc0\xaf',b'\xe0\x80\x80',b'\xed\xa0\x80',b'\xf4\x90\x80\x80',b'\xf5\x80\x80\x80',b'\xf0\x9f\x98'):
        yield frame([domain,b'Q'+bad,b'0',b'0',b'0']),'reject'
    for fields in ([b'wrong',b'Q',b'0',b'0',b'0'],[domain,b'',b'0',b'0',b'0'],[domain,b'Q',b'2',b'0',b'0'],[domain,b'Q',b'0',b'01',b'0'],[domain,b'Q',b'0',b'999999',b'0'],[domain,b'Q',b'0',b'1',b'',b'INT',b'0',b'0'],[domain,b'Q',b'0',b'1',b'p',b'X',b'0',b'0']):
        yield frame(fields),'reject'
    for data in (b'01:a',b'999999:x',b'1234567:x',b':',b'-1:x'):
        yield data,'reject'


def main():
    cases=list(corpus()); lines=''.join(data.hex()+'\n' for data,_ in cases)
    if sys.argv[1:]==['--emit']:
        print(lines,end='');return
    if len(sys.argv)!=3 or sys.argv[1]!='--check': raise SystemExit('usage: --emit or --check DECODER')
    p=subprocess.run([sys.argv[2]],input=lines,text=True,capture_output=True,timeout=30,check=True)
    expected=[want for _,want in cases]
    if p.stdout.splitlines()!=expected: raise AssertionError('decoder disagreement')
    print(f'{len(cases)} cases; {sum(w.startswith("ok ") for w in expected)} valid, zero disagreements')


if __name__=='__main__':
    main()
