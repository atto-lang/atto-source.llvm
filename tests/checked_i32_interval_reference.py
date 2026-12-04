from itertools import product
from operator import add,sub,mul,lt,le,gt,ge,eq,ne
OPS=(add,sub,mul)
PREDS=(lt,le,gt,ge,eq,ne)
INV=(ge,gt,le,lt,ne,eq)

def bounds(i,j):
 a,b=i;c,d=j
 return ((a+c,b+d),(a-d,b-c),(min(a*c,a*d,b*c,b*d),max(a*c,a*d,b*c,b*d)))
def possible(i,j):
 a,b=i;c,d=j
 return (a<d,a<=d,b>c,b>=c,a<=d and c<=b,not(a==b==c==d))
def restrict(i,k,n):
 a,b=i
 v=((a,min(b,k-1)),(a,min(b,k)),(max(a,k+1),b),(max(a,k),b),(max(a,k),min(b,k)),(a+(a==k),b-(a!=k and b==k)))[n]
 return v if v[0]<=v[1] else None

def contains(i,x):return i is not None and i[0]<=x<=i[1]
def join(a,b):return b if a is None else a if b is None else (min(a[0],b[0]),max(a[1],b[1]))

def check(points,minimum,maximum):
 intervals=[(a,b) for a in points for b in points if a<=b]
 vals={i:[x for x in points if contains(i,x)] for i in intervals}
 arithmetic=predicates=refinements=lazy=0
 for i,j in product(intervals,repeat=2):
  bs=bounds(i,j);ps=possible(i,j)
  for x,y in product(vals[i],vals[j]):
   for op,(lo,hi) in zip(OPS,bs):
    z=op(x,y);assert lo<=z<=hi
    if minimum<=lo<=hi<=maximum:assert minimum<=z<=maximum
    arithmetic+=1
   for p,q in zip(PREDS,ps):
    assert not p(x,y) or q
    predicates+=1
 for i,k,n in product(intervals,points,range(6)):
  yes=restrict(i,k,n);no=restrict(i,k,PREDS.index(INV[n]))
  for x in vals[i]:
   assert contains(yes if PREDS[n](x,k) else no,x)
   assert contains(join(yes,no),x)
   refinements+=1
 # all signed predicates, thresholds and AND/OR for full-domain input
 full=(minimum,maximum)
 for k,l,n,m in product(points,points,range(6),range(6)):
  a=restrict(full,k,n);b=restrict(full,k,PREDS.index(INV[n]));
  for conj in (True,False):
   entry=a if conj else b
   c=restrict(entry,l,m) if entry is not None else None
   d=restrict(entry,l,PREDS.index(INV[m])) if entry is not None else None
   yes,no=(c,join(b,d)) if conj else (join(a,c),d)
   for x in points:
    actual=(PREDS[n](x,k) and PREDS[m](x,l)) if conj else (PREDS[n](x,k) or PREDS[m](x,l))
    assert contains(yes if actual else no,x)
    lazy+=1
 return dict(intervals=len(intervals),arithmetic=arithmetic,predicates=predicates,refinements=refinements,lazy=lazy)
if __name__=='__main__':
 print('EXHAUSTIVE_SIGNED_4',check(list(range(-8,8)),-8,7))
 print('I32_SELECTED_BOUNDARY',check([-2**31,-2**31+1,-65536,-46341,-46340,-2,-1,0,1,2,46340,46341,65536,2**31-2,2**31-1],-2**31,2**31-1))
 print('PASS: reference abstraction only; not production compiler execution')
