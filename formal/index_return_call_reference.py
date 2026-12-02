from itertools import product
from collections import Counter
# A bounded abstraction of direct_return_call's structural and type checks.
# This deliberately does not model the compiler AST or its admission pass.
args = [('literal-int','int',None),('literal-bool','bool',None),('var-int','int','x'),('var-bool','bool','b'),('unknown-var','int','z'),('computed','int',None)]
def candidate(targets, expected, operands, simple, positional, result_match):
    if not simple or not positional or not result_match or targets != 1 or len(expected) != len(operands): return None
    out=[]
    for t,(k,v,n) in zip(expected,operands):
        if k not in ('literal-int','literal-bool','var-int','var-bool') or t!=v: return None
        out.append((n,) if n else ())
    return tuple(out)
def oracle(targets, expected, operands, simple, positional, result_match):
    allowed = {('literal-int','int',None):('int',()),('literal-bool','bool',None):('bool',()),('var-int','int','x'):('int',('x',)),('var-bool','bool','b'):('bool',('b',))}
    if (targets,simple,positional,result_match)!=(1,True,True,True): return None
    if any(a not in allowed for a in operands): return None
    mapped=tuple(allowed[a] for a in operands)
    if tuple(t for t,_ in mapped)!=expected: return None
    return tuple(r for _,r in mapped)
count=admit=0
for n in range(4):
  for expected in product(('int','bool'),repeat=n):
    for k in range(4):
      for operands in product(args, repeat=k):
        for targets,simple,positional,result_match in product(range(3),(False,True),(False,True),(False,True)):
          a=candidate(targets,expected,operands,simple,positional,result_match)
          b=oracle(targets,expected,operands,simple,positional,result_match)
          if a!=b: raise AssertionError((targets,expected,operands,simple,positional,result_match,a,b))
          count+=1; admit+=a is not None
print(f'CALL_REFERENCE_MODEL_PASS cases={count} admitted={admit}')
