"""Independent event-log oracle; exhaustive reachable-state transition comparison.
Fixed 2 owner IDs, 3 alias handles, 2 nested frames, max 2 projections per owner/frame.
Moves are permanent; rejection does not mutate state; exit/abort release current frame.
"""
from collections import deque
from pathlib import Path
import json
OPS=['E','X','A']+[op+str(h) for h in range(3) for op in 'PRMT']
INIT=(frozenset(),()) # moved, stack of tuples of (owner, loan-kind)
def step(s,op,mut=''):
    moved,frames=s
    if op=='E':return (True,(moved,frames+((),))) if len(frames)<2 else (False,s)
    if op in ('X','A'):
        if not frames:return False,s
        if mut=='drop_outer' and len(frames)==2:return True,(moved,((),))
        if mut=='undo_move' and op=='A':return True,(frozenset(),frames[:-1])
        return True,(moved,frames[:-1])
    if not frames:return False,s
    kind,h=op[0],int(op[1]);owner=(1 if h==1 else 0) if mut!='alias_split' else h
    loans=[k for frame in (frames[-1:] if mut=='ignore_outer' else frames) for o,k in frame if o==owner]
    if owner in moved or 'M' in loans:return False,s
    if kind in 'MT' and 'P' in loans:return False,s
    if kind=='P' and frames[-1].count((owner,'P'))==2:return False,s
    if kind=='T':return True,(moved|{owner},frames)
    if kind in 'PM':return True,(moved,frames[:-1]+(tuple(sorted(frames[-1]+((owner,kind),))),))
    return True,s

def encode(s):
    moved,frames=s;n=len(frames)
    for o in range(2):n=n*2+int(o in moved)
    for f in frames+((),)*(2-len(frames)):
        for o in range(2):n=(n*3+f.count((o,'P')))*2+int((o,'M') in f)
    return n

def main():
    queue=deque([INIT]); traces={INIT:()}; cases=[]; mutants=dict.fromkeys(('drop_outer','undo_move','alias_split','ignore_outer'),0); witnesses={}
    while queue:
        s=queue.popleft(); prefix=traces[s]
        for op in OPS:
            ok,n=step(s,op); trace=prefix+(op,)
            cases.append({'ops':trace,'ok':ok,'snapshot':encode(n)})
            for m in mutants:
                bad=step(s,op,m)
                if bad!=(ok,n):
                    mutants[m]+=1; witnesses.setdefault(m,{'prefix':prefix,'op':op,'expected': [ok,encode(n)]})
            if n not in traces:traces[n]=trace;queue.append(n)
    assert all(mutants.values()),mutants
    # Serialize all transitions for independent C++ and JS implementations.
    with open('cases.tsv','w') as f:
        for c in cases:f.write(','.join(c['ops'])+'\t'+str(int(c['ok']))+'\t'+str(c['snapshot'])+'\n')
    Path('summary.json').write_text(json.dumps({'states':len(traces),'transitions':len(cases),'mutants':mutants,'witnesses':witnesses},indent=2)+'\n')
    print(Path('summary.json').read_text())
if __name__=='__main__':main()
