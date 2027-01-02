"""Bounded compile-time admission of two owners; no actual compiler execution."""
from itertools import product
OPS=tuple(product(range(2), 'PMTR'))
# P=project/shared loan, M=exclusive borrow, T=move, R=ordinary read.
def incremental(seq, mutant=''):
    state=[[False,0,False] for _ in range(2)] # moved, shared, exclusive
    for owner,op in seq:
        moved,shared,exclusive=state[owner]
        if moved or exclusive and mutant!='ignore_exclusive': return False
        if op=='P':
            if mutant!='early_release': state[owner][1]+=1
        elif op=='M':
            if shared and mutant!='ignore_shared_mut': return False
            state[owner][2]=True
        elif op=='T':
            if shared and mutant!='ignore_shared_move': return False
            state[owner][0]=True
    return True

def oracle(seq):
    # Every earlier use that acquires an exclusive loan or moves an owner
    # precludes any later use of that owner. A shared projection precludes
    # later moves and exclusive borrows, but allows further reads/projections.
    return all(a!=b or (x not in 'MT' and (x!='P' or y not in 'MT'))
               for i,(a,x) in enumerate(seq) for b,y in seq[i+1:])

def main():
    mutants=dict.fromkeys(('early_release','ignore_shared_mut','ignore_shared_move','ignore_exclusive'),0)
    count=0
    for n in range(6):
        for seq in product(OPS,repeat=n):
            want=oracle(seq)
            assert incremental(seq)==want,seq
            for m in mutants: mutants[m]+=incremental(seq,m)!=want
            count+=1
    assert all(mutants.values()),mutants
    print('lexical loan histories',count,'negative controls',mutants)
if __name__=='__main__':main()
