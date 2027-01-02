from model import INIT,step
examples={
 'drop_outer':['E','P0','E','X','T2'],
 'undo_move':['E','T0','A','E','R2'],
 'alias_split':['E','P0','M2'],
 'ignore_outer':['E','P0','E','M2'],
}
def replay(seq,mut=''):
 s=INIT
 for op in seq:ok,s=step(s,op,mut)
 return ok
for m,seq in examples.items():
 assert replay(seq) is False and replay(seq,m) is True,(m,seq)
 print(m,','.join(seq),'reference=reject mutant=accept')
