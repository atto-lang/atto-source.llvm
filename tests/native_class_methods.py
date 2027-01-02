#!/usr/bin/env python3
"""Real instance-method/qualified-class lowering, with receiver ownership gates."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

COUNTER = '''pub define class Counter as
  let int value=40;
  pub read():int{return self.value;}
  pub add(mut self)(int n):void{self.value=self.value+n;return;}
end
'''

def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, text=True, timeout=45, **kwargs)

def main():
    p=argparse.ArgumentParser()
    p.add_argument('--compiler',required=True)
    p.add_argument('--clang',required=True)
    p.add_argument('--sanitize',action='store_true')
    p.add_argument('--opt-levels', nargs='+', choices=('O0', 'O1', 'O2'), default=('O0', 'O2'),
                   help='Native Clang optimization levels; default verifies both O0 and O2')
    p.add_argument('--java-command',nargs='+')
    a=p.parse_args()
    positives=[
        # A class parameter without a word is a read loan; the caller keeps the owner.
        ('plain-class-parameter', {'main.atto': '''define class ValueCell as pub let int value=7;
          pub sum(ValueCell other):int{return self.value+other.value;}end
          fnc read(ValueCell other):int{return other.value;}
          fnc twice(other: ValueCell):int{return read(other)+read(borrow! other);}
          fnc both(ValueCell left, ValueCell right):int{return left.value+right.value;}
          pub fnc main():int{let ValueCell c=new ValueCell();return twice(c)+both(c,c)+c.sum(c);}'''}),
        # `borrow!` of a copyable value into a plain parameter reads it.
        ('plain-copyable-parameter', {'main.atto': '''define class ValueCell as pub let int value=7;end
          fnc read(int n):int{return n;}
          fnc pick(bool b):int{if b do return 1;fi return 0;}
          pub fnc main():int{let ValueCell c=new ValueCell();val int n=17;val b=true;
            val int a=read(borrow! n)+read(borrow! c.value);return a+read(n: borrow! n)+pick(borrow! b);}'''}),
        ('canonical-field-set-arrow', {'main.atto': 'define class Flag as pub let int count=2; end pub fnc main():int{val Flag f=new Flag();set f.count <- f.count+40;return f.count;}'}),
        ('canonical-mut-parameter-reloan', {'main.atto': """
          define class Budget as pub let int remaining=40;end
          fnc change(mut Budget b):void{set b.remaining <- b.remaining+1;return;}
          fnc forward(mut Budget b):void{change(b);change(b);return;}
          pub fnc main():int{val Budget b=new Budget();forward(borrow! b);return b.remaining;}
        """}),
        ('canonical-val-mut-field', {'main.atto': """
          define class Holder as pub val mut int fixed=42; end
          pub fnc main():int{val Holder h=new Holder();return h.fixed;}
        """}),
        ('private-field-read', {'main.ores':COUNTER+'pub fnc main():int{let Counter c=new Counter();return c.read()+2;}'}),
        ('mutable-receiver', {'main.ores':COUNTER+'pub fnc main():int{let mut Counter c=new Counter();c.add(2);return c.read();}'}),
        ('private-self-call', {'main.ores':'''define class ValueCell as let int value=42;
          hidden():int{return self.value;}
          pub read():int{return self.hidden();} end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.read();}'''}),
        ('explicit-arity-slots', {'main.ores':'''define class ValueCell as let int value=40;
          pub read():int{return self.value;}
          pub read(int n):int{return self.value+n;} end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.read(2);}'''}),
        ('constructor-before-methods', {'main.ores':'''pub define class ValueCell as let int value=start;
          pub constructor(int start){return;}
          pub read()->int{return self.value;} end
          pub fnc main():int{let ValueCell b=new ValueCell(42);return b.read();}'''}),
        # Contextual introducers must not steal methods that are literally
        # named mtd()/method(); all are native-linked executable guests.
        ('bare-mtd-name', {'main.ores':'''define class ValueCell as let int value=40;
          pub mtd():int{return self.value+2;}end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.mtd();}'''}),
        ('bare-method-name', {'main.ores':'''define class ValueCell as let int value=40;
          pub method():int{return self.value+2;}end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.method();}'''}),
        ('canonical-mtd-marker', {'main.ores':'''define class ValueCell as let int value=40;
          pub mtd add(int value):int{return self.value+value;}end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.add(2);}'''}),
        ('legacy-fnc-marker', {'main.ores':'''define class ValueCell as let int value=40;
          pub fnc add(int value):int{return self.value+value;}end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.add(2);}'''}),
        ('nested-contextual-names', {'main.ores':'''define class ValueCell as let int value=40;
          pub mtd method():int{return self.value+1;}
          pub mtd mtd():int{return self.value+1;}end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.method()+b.mtd()-40;}'''}),

        ('shared-reborrow', {'main.ores':COUNTER+'''fnc read(borrow Counter c):int{return c.read()+2;}
          pub fnc main():int{let Counter c=new Counter();return read(rt borrow c);}'''}),
        ('exclusive-reborrow', {'main.ores':COUNTER+'''fnc bump(borrow mut Counter c):void{c.add(2);return;}
          pub fnc main():int{let mut Counter c=new Counter();bump(rt mut borrow c);return c.read();}'''}),
        ('same-type-private-local', {'main.ores':'''define class ValueCell as let int value=21;
          pub read():int{let ValueCell other=new ValueCell();return self.value+other.value;} end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.read();}'''}),
        ('method-main-is-not-entry', {'main.ores':'''define class ValueCell as let int value=42;
          pub main():int{return self.value;} end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.main();}'''}),
        ('imported-public-class', {'main.ores':'''import module Lib from "./lib";
          pub fnc main():int{let mut Lib.Counter c=new Lib.Counter();c.add(2);return c.read();}''',
          'lib.ores':'define module Lib as '+COUNTER+' end'}),
        ('imported-nominal-identities', {'main.ores':'''import module A from "./a";import module B from "./b";
          pub fnc main():int{let A.ValueCell a=new A.ValueCell();let B.ValueCell b=new B.ValueCell();const x:int=a.read();const y:int=b.read();return x+y;}''',
          'a.ores':'define module A as pub define class ValueCell as let int value=20;pub read():int{return self.value;} end end',
          'b.ores':'define module B as pub define class ValueCell as let int value=22;pub read():int{return self.value;} end end'}),
        ('imported-data-only-class', {'main.ores':'''import module Lib from "./lib";
          pub fnc main():int{let Lib.ValueCell b=new Lib.ValueCell();return b.value;}''',
          'lib.ores':'define module Lib as pub define class ValueCell as pub let int value=42;end end'}),
    ]
    positives.append(('module-class-helper', {
        'main.ores':'import module Lib from "./lib";pub fnc main():int{return Lib.answer();}',
        'lib.ores':'define module Lib as '+COUNTER+'pub fnc answer():int{let mut Counter c=new Counter();c.add(2);return c.read();}end',
    }))
    positives.append(('ordinary-send-is-not-actor-send', {
        'main.ores':'define class Sender as let int value=40;pub send(int n):int{return self.value+n;}end pub fnc main():int{let Sender s=new Sender();return s.send(2);}',
    }))
    # The receiver is declaration metadata, not a caller argument. These
    # run as native LLVM guests (with the normal ASan/UBSan variant).
    positives.extend([
        ('inline-read-self', {'main.ores':'''define class ValueCell as let int value=40;
          pub read(self, int n):int{return self.value+n;}end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.read(2);}'''}),
        ('zero-value-inline-read-self', {'main.ores':'''define class ValueCell as let int value=40;
          pub read(self):int{return self.value+2;}end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.read();}'''}),
        ('inline-mut-self', {'main.ores':'''define class ValueCell as let int value=40;
          pub add(mut self, int n):void{self.value=self.value+n;return;}
          pub read():int{return self.value;}end
          pub fnc main():int{let mut ValueCell b=new ValueCell();b.add(2);return b.read();}'''}),
        ('zero-value-split-mut-self', {'main.ores':'''define class ValueCell as let int value=40;
          pub read(mut self)():int{return self.value+2;}end
          pub fnc main():int{let mut ValueCell b=new ValueCell();return b.read();}'''}),
        ('distinct-names-same-arity', {'main.ores':'''define class ValueCell as let int value=40;
          pub x(int n):int{return n;}
          pub y(mut self, int n):int{return self.value+n;}end
          pub fnc main():int{let mut ValueCell b=new ValueCell();return b.x(1)+b.y(1);}'''}),
    ])
    positives.extend([
        ('static-overload', {'main.ores': '''define class Counter as
          pub static fnc answer():int{return 2;}
          pub static fnc answer(int n):int{return 40+n;}end
          pub fnc main():int{return Counter.answer(Counter.answer());}'''}),
        ('static-private-in-class', {'main.ores': '''define class Counter as
          static fnc base():int{return 40;}
          pub static fnc answer():int{return Counter.base()+2;}end
          pub fnc main():int{return Counter.answer();}'''}),
        ('static-and-instance-same-arity', {'main.ores': '''define class Counter as let int value=40;
          pub static fnc answer():int{return 2;} pub answer():int{return self.value;}end
          pub fnc main():int{let Counter c=new Counter();return Counter.answer()+c.answer();}'''}),
        ('static-imported-class', {'main.ores': '''import module Lib from "./lib.atto";
          pub fnc main():int{return Lib.Counter.answer();}''',
          'lib.atto': '''define module Lib as pub define class Counter as
          pub static fnc answer():int{return 42;}end end'''}),
        ('static-imported-module-helper', {'main.ores': '''import module Lib from "./lib.atto";
          pub fnc main():int{return Lib.answer();}''',
          'lib.atto': '''define module Lib as define class Counter as
          pub static fnc answer():int{return 42;}end
          pub fnc answer():int{return Counter.answer();}end'''}),
    ])
    positives.append(('single-body-typed', {'main.atto':'''pub define class ValueCell as
  final int value;
  pub initialize(int start):void {self.value=start;}
  pub read():int{return self.value;}
end
pub fnc main():int{let ValueCell v=new ValueCell(42);return v.read();}
'''}))
    positives.append(('single-body-assigned', {'main.atto':'''pub define class ValueCell as
  let int value;
  pub constructor(int start) {self.value=start;}
  pub read():int{return self.value;}
end
pub fnc main():int{let ValueCell v=new ValueCell(42);return v.read();}
'''}))
    linked_main='import module Lib from "./lib";pub fnc main():int{let Lib.ValueCell v=new Lib.ValueCell();return v.answer();}'
    linked_class="""pub define class ValueCell as let int value=40;
        read():int{return self.value;} pub answer():int{return read()+2;} end"""
    for label,outer in [('local-only',''),('over-free','fnc read():int{return 97;}')]:
        positives.append(('imported-implicit-'+label, {
            'main.ores':linked_main,
            'lib.ores':'define module Lib as '+outer+linked_class+' end'}))
    java_unsupported={'imported-public-class','imported-nominal-identities','imported-data-only-class'}
    # New guest fixtures use .atto; both the native LLVM compiler and the
    # Java reference can run these through the existing differential harness.
    implicit_self = Path(__file__).resolve().parent / 'fixtures' / 'implicit-self'
    for case in ('private-helper', 'arity', 'mut-receiver',
                 'family-over-free', 'scoped-shadow-does-not-leak',
                 'sibling-branch-shadow', 'index-binder-does-not-leak'):
        positives.append(('implicit-' + case, {
            'main.atto': (implicit_self / (case + '.atto')).read_text()
        }))
    negatives=[
        ('canonical-mut-owner-missing-request',
         'define class Budget as pub let int remaining=40;end fnc change(mut Budget b):void{set b.remaining <- 42;return;} pub fnc main():int{val Budget b=new Budget();change(b);return b.remaining;}',
         {}, 'borrowed argument requires explicit'),
        ('canonical-mut-readonly-upgrade',
         'define class Budget as pub let int remaining=40;end fnc change(mut Budget b):void{set b.remaining <- 42;return;} fnc forward(Budget b):void{change(borrow! b);return;} pub fnc main():int{return 0;}',
         {}, 'cannot mutably reborrow shared parameter'),
        ('canonical-mut-double-loan',
         'define class Budget as pub let int remaining=40;end fnc change(mut Budget a, mut Budget b):void{set a.remaining <- b.remaining;return;} pub fnc main():int{val Budget b=new Budget();change(borrow! b, borrow! b);return b.remaining;}',
         {}, 'active native borrow'),
        ('canonical-private-field-set-arrow', 'define class Flag as let int count=2;end pub fnc main():int{val Flag f=new Flag();set f.count <- 42;return 0;}',{},'private class field'),
        ('public-constructor-private-class', 'define class ValueCell as let int value=42;pub constructor(){return;}end pub fnc main():int{return 0;}',{},'public constructor requires a public class'),
        ('field-method-collision', 'define class ValueCell as let int read=42;pub read():int{return 42;}end pub fnc main():int{return 0;}',{},'field/method name collision'),
        ('split-arrow-not-an-operator', 'define class ValueCell as let int value=42;pub read() - > int{return self.value;}end pub fnc main():int{return 0;}',{},"expected '->'"),
        ('private-field', COUNTER+'pub fnc main():int{let Counter c=new Counter();return c.value;}',{},'private class field'),
        ('private-method', '''define class ValueCell as let int value=42;hidden():int{return self.value;}end
          pub fnc main():int{let ValueCell b=new ValueCell();return b.hidden();}''',{},'private instance method'),
        ('readonly-write', '''define class ValueCell as let int value=42;
          pub write(self):void{self.value=2;return;}end pub fnc main():int{return 0;}''',{},'shared class borrow'),
        ('immutable-owner-mut-method', COUNTER+'pub fnc main():int{let Counter c=new Counter();c.add(2);return c.read();}',{},'immut'),
        ('shared-receiver-escalation', COUNTER+'''fnc bad(borrow Counter c):int{c.add(2);return 0;}
          pub fnc main():int{return 0;}''',{},'mutably reborrow shared'),
        ('duplicate-method-arity', '''define class ValueCell as let int value=42;
          pub read(int n):int{return n;} pub read(borrow int n):int{return n;}end
          pub fnc main():int{return 0;}''',{},'duplicate native method'),
        ('cross-marker-duplicate-arity', '''define class ValueCell as let int value=40;
          pub mtd read():int{return self.value;}
          pub fnc read():int{return self.value;}end
          pub fnc main():int{return 0;}''',{},'duplicate native method name/arity'),
        ('obsolete-method-marker', '''define class ValueCell as let int value=40;
          pub method add(int value):int{return self.value+value;}end
          pub fnc main():int{return 0;}''',{},'obsolete method introducer'),
        ('double-method-introducer', '''define class ValueCell as let int value=40;
          pub mtd method read():int{return self.value;}end
          pub fnc main():int{return 0;}''',{},'native duplicate instance method introducer'),
        ('double-fnc-introducer', '''define class ValueCell as let int value=40;
          pub fnc mtd read():int{return self.value;}end
          pub fnc main():int{return 0;}''',{},'native duplicate instance method introducer'),
        ('double-legacy-introducer', '''define class ValueCell as let int value=40;
          pub method fnc read():int{return self.value;}end
          pub fnc main():int{return 0;}''',{},'native duplicate instance method introducer'),

        # Equal receiver-erased slots always conflict, regardless of mutability,
        # declaration order, parameter type, or inline/split self spelling.
        ('implicit-then-mut-zero', '''define class Foo as
          x():void{return;} x(mut self)():void{return;}end
          pub fnc main():int{return 0;}''',{},"duplicate native method name/arity 'x/0'"),
        ('mut-then-implicit-zero', '''define class Foo as
          x(mut self)():void{return;} x():void{return;}end
          pub fnc main():int{return 0;}''',{},"duplicate native method name/arity 'x/0'"),
        ('implicit-then-inline-mut-one', '''define class Foo as
          x(int n):int{return n;} x(mut self, int n):int{return n;}end
          pub fnc main():int{return 0;}''',{},"duplicate native method name/arity 'x/1'"),
        ('inline-mut-then-implicit-one', '''define class Foo as
          x(mut self, int n):int{return n;} x(int n):int{return n;}end
          pub fnc main():int{return 0;}''',{},"duplicate native method name/arity 'x/1'"),
        ('inline-read-then-split-mut-one', '''define class Foo as
          x(self, int n):int{return n;} x(mut self)(int n):int{return n;}end
          pub fnc main():int{return 0;}''',{},"duplicate native method name/arity 'x/1'"),
        ('read-and-mut-zero', '''define class Foo as
          x(self):int{return 1;} x(mut self):int{return 2;}end
          pub fnc main():int{return 0;}''',{},"duplicate native method name/arity 'x/0'"),
        ('wrong-method-arity', COUNTER+'pub fnc main():int{let Counter c=new Counter();return c.read(1,2);}',{},'explicit call arity'),
        ('method-field-take', '''define class ValueCell as let int value=42;
          pub take(mut self)():int{return rt take self.value;}end pub fnc main():int{return 0;}''',{},'borrow'),
        ('method-final-write', '''define class ValueCell as final int value=42;
          pub write(mut self)():void{self.value=2;return;}end pub fnc main():int{return 0;}''',{},'final class field'),
        ('method-receiver-alias', '''define class ValueCell as let int value=42;
          pub read():int{return self.value;}
          pub combine(mut self)(borrow ValueCell other):int{return other.read();}end
          pub fnc main():int{let mut ValueCell b=new ValueCell();return b.combine(rt borrow b);}''',{},'active native borrow'),
        ('foreign-private-class', '''import module Lib from "./lib";
          pub fnc main():int{let Lib.ValueCell b=new Lib.ValueCell();return b.read();}''',
          {'lib.ores':'define module Lib as define class ValueCell as let int value=42;pub read():int{return self.value;}end end'},'private imported class'),
        ('foreign-private-constructor', '''import module Lib from "./lib";
          pub fnc main():int{let Lib.ValueCell b=new Lib.ValueCell(42);return b.read();}''',
          {'lib.ores':'define module Lib as pub define class ValueCell as let int value=start;constructor(int start){return;}pub read():int{return self.value;}end end'},'private imported constructor'),
        ('foreign-nominal-mismatch', '''import module A from "./a";import module B from "./b";
          fnc read(borrow A.ValueCell b):int{return b.read();}
          pub fnc main():int{let B.ValueCell b=new B.ValueCell();return read(rt borrow b);}''',
          {'a.ores':'define module A as pub define class ValueCell as let int value=42;pub read():int{return self.value;}end end',
           'b.ores':'define module B as pub define class ValueCell as let int value=42;pub read():int{return self.value;}end end'},'borrowed argument type mismatch'),
        ('plain-class-parameter-write', '''define class ValueCell as pub let int value=42;end
          fnc change(ValueCell other):int{set other.value <- 1;return other.value;}
          pub fnc main():int{let mut ValueCell c=new ValueCell();return change(c);}''',{},'cannot mutate through shared class borrow'),
        ('plain-class-parameter-escalation', '''define class ValueCell as pub let int value=42;end
          fnc change(mut ValueCell other):void{set other.value <- 1;}
          fnc pass(ValueCell other):int{change(borrow! other);return other.value;}
          pub fnc main():int{let mut ValueCell c=new ValueCell();return pass(c);}''',{},'cannot mutably reborrow shared parameter'),
        ('plain-class-parameter-transfer', '''define class ValueCell as pub let int value=42;end
          fnc read(ValueCell other):int{return other.value;}
          pub fnc main():int{let ValueCell c=new ValueCell();return read(take! c);}''',{},'only reads its value; declare it rebind or mut'),
        ('plain-copyable-parameter-exclusive', '''fnc read(int n):int{return n;}
          pub fnc main():int{let int n=1;return read(borrow! mut n);}''',{},'may only be passed to a borrowed parameter'),
        ('plain-class-parameter-after-move', '''define class ValueCell as pub final int value=42;end
          fnc consume(rebind ValueCell other):int{return other.value;}
          fnc read(ValueCell other):int{return other.value;}
          pub fnc main():int{let ValueCell c=new ValueCell();let int first=consume(take! c);return first+read(c);}''',{},'borrow of moved class'),
        ('static-no-instance-receiver', '''define class ValueCell as let int value=42;
          pub static fnc read():int{return 1;}end
          pub fnc main():int{let ValueCell cell=new ValueCell();return cell.read();}''',{},'unknown method'),
        ('instance-no-type-receiver', '''define class ValueCell as let int value=42;
          pub read():int{return self.value;}end pub fnc main():int{return ValueCell.read();}''',{},'unknown static member'),
        ('private-static-member', '''define class ValueCell as static fnc read():int{return 42;}end
          pub fnc main():int{return ValueCell.read();}''',{},'private static member'),
        ('static-no-self', '''define class ValueCell as let int value=42;
          pub static fnc read():int{return self.value;}end pub fnc main():int{return 0;}''',{},'expected int expression'),
        ('duplicate-static-member', '''define class ValueCell as
          pub static fnc read():int{return 42;} static fnc read():int{return 0;}end
          pub fnc main():int{return 0;}''',{},'duplicate native static member'),
        # Source-only ancestry is NOT native class lowering: these must reject
        # before producing LLVM IR, regardless of whether main uses the class.
        ('class-inheritance-vtable-unimplemented', '''define class Base as
          pub value():int{return 1;}end
          define class Child extends Base as
          pub value():int{return 2;}end
          pub fnc main():int{return 0;}''',{},'NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native class inheritance requires originating-slot authority and vtable lowering; no IR emitted'),
        ('class-interface-witness-unimplemented', '''define class Child implements Named as
          pub name():int{return 42;}end
          pub fnc main():int{return 0;}''',{},'NATIVE_CLASS_INHERITANCE_UNSUPPORTED'),
        ('class-multiple-inheritance-unimplemented', '''define class Left as end
          define class Right as end
          define class Diamond extends Left, Right as end
          pub fnc main():int{return 0;}''',{},'NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native class inheritance requires originating-slot authority and vtable lowering; no IR emitted'),
        ('escaped-bound-method', COUNTER+'pub fnc main():int{let Counter c=new Counter();return c.read;}',{},'unknown class field'),
    ]
    negatives.extend([
        ('imported-wrong-arity',linked_main,{'lib.ores':'define module Lib as fnc read():int{return 40;} '+
             linked_class.replace('read():int','read(int n):int')+' end'},'wrong implicit call arity'),
        ('implicit-double-constructor-body', '''pub define class ValueCell as
  final int value;
  pub initialize(int start):void {self.value=start;} {return;}
  pub read():int{return self.value;}
end
pub fnc main():int{let ValueCell v=new ValueCell(42);return v.read();}
''', {},
         'native scalar constructor must be the last class member'),
        ('implicit-readonly-self-cannot-mutate',
         (implicit_self / 'mut-receiver.atto').read_text().replace('answer(mut self)()', 'answer(self)'), {},
         "cannot mutably reborrow shared parameter 'self'"),
        ('implicit-wrong-arity-no-free-fallback',
         (implicit_self / 'wrong-arity-no-free-fallback.atto').read_text(), {},
         'wrong implicit call arity'),
        ('implicit-shadowed-parameter',
         (implicit_self / 'shadowed-parameter.atto').read_text(), {},
         'unqualified method call is shadowed'),
        ('implicit-scoped-shadow-in-branch',
         (implicit_self / 'scoped-shadow-in-branch.atto').read_text(), {},
         'unqualified method call is shadowed'),
        ('implicit-nested-branch-shadow',
         (implicit_self / 'nested-branch-shadow.atto').read_text(), {},
         'unqualified method call is shadowed'),
        ('implicit-index-binder-shadows-in-loop',
         (implicit_self / 'index-binder-shadows-in-loop.atto').read_text(), {},
         'unqualified method call is shadowed'),
        ('implicit-sealed-actor-missing-canonical-receive',
         (implicit_self / 'sealed-actor-not-ready.atto').read_text(), {},
         'an actor needs one receive(ActorMail<int>) handler'),
    ])
    # This must be a real compiler/linker/guest suite, not source-only matching.
    # Normalize and deduplicate optimization levels before invoking any tools.
    levels=tuple(dict.fromkeys(a.opt_levels))
    assert levels, 'at least one Clang optimization mode must execute'
    passed=compared=0
    linked_and_executed=0
    with tempfile.TemporaryDirectory(prefix='ores-native-method-') as temporary:
        root=Path(temporary)
        for name,files in positives:
            directory=root/name;directory.mkdir()
            for path,source in files.items():(directory/path).write_text(source)
            source=directory/('main.atto' if 'main.atto' in files else 'main.ores')
            result=run([a.compiler,str(source)])
            if result.returncode:raise AssertionError((name,result.stderr))
            if not result.stdout.strip():
                raise AssertionError(('empty compiler output', name, result.stderr))
            (directory/'main.ll').write_text(result.stdout)
            for level in levels:
                executable=directory/('main-'+level+('-san' if a.sanitize else ''))
                command=[a.clang,'-'+level,str(directory/'main.ll'),'-o',str(executable)]
                if a.sanitize:
                    command[1:1]=['-fsanitize=address,undefined','-fno-omit-frame-pointer']
                linked=run(command)
                if linked.returncode:
                    raise AssertionError(('clang link',name,level,linked.returncode,linked.stderr))
                # ASan/UBSan must be fatal; do not count a sanitizer report
                # followed by an apparent successful exit as an execution pass.
                guest_env=os.environ.copy()
                if a.sanitize:
                    # LeakSanitizer is unsupported by Apple ASan; keep fatal
                    # ASan/UBSan enabled, and retain leak detection elsewhere.
                    leaks = 0 if sys.platform == 'darwin' else 1
                    guest_env['ASAN_OPTIONS']=f'detect_leaks={leaks}:halt_on_error=1:abort_on_error=1'
                    guest_env['UBSAN_OPTIONS']='halt_on_error=1:abort_on_error=1'
                ran=run([str(executable)],env=guest_env)
                if ran.returncode!=42 or ('AddressSanitizer' in ran.stderr or 'runtime error:' in ran.stderr):
                    raise AssertionError(('native guest',name,level,ran.returncode,ran.stderr))
                linked_and_executed+=1
            if a.java_command and name not in java_unsupported:
                reference=run([*a.java_command,str(source)])
                if reference.returncode!=42:raise AssertionError(('Java differential',name,reference.returncode,reference.stderr))
                compared+=1
            passed+=1
        for name,source,dependencies,diagnostic in negatives:
            directory=root/name;directory.mkdir()
            guest_name='main.atto' if name.startswith('implicit-') else 'main.ores'
            (directory/guest_name).write_text(source)
            for path,text in dependencies.items():(directory/path).write_text(text)
            result=run([a.compiler,str(directory/guest_name)])
            if (result.returncode != 1 or result.stdout or
                    not result.stderr.startswith('oreslang-llvmc: ') or
                    diagnostic not in result.stderr):
                raise AssertionError((name,diagnostic,result.returncode,result.stdout[:80],result.stderr))
            passed+=1
    expected_native=len(positives)*len(levels)
    if linked_and_executed!=expected_native or not passed or not negatives:
        raise AssertionError(('incomplete native execution',linked_and_executed,expected_native,passed))
    print(f'PASS native class methods: {passed} cases, {linked_and_executed} linked/executed native guests, levels={list(levels)}, Java differential={compared}, sanitized={a.sanitize}; qualified imported construction is native-only (current Java runtime rejects it)')

if __name__=='__main__':main()
