// Receiving parameters (`mut C c`, `rebind C c` with `take!`) and named loans
// (`val v = borrow! c`), and methods that do not spell their receiver. Every accepted program is compiled, linked and run; its
// exit status is the expected value. Every rejected program names its error.
//
// node tests/named_class_loans.mjs <oreslang-llvmc> <clang>
import { execFile } from 'node:child_process';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const [compiler, clang] = process.argv.slice(2).map(p => resolve(p));
if (!clang) throw new Error('usage: named_class_loans.mjs <oreslang-llvmc> <clang>');
const sources = join(dirname(fileURLToPath(import.meta.url)), '../src/main/cpp');
const runtime = join(sources, 'oreslang/runtime/NativeIntArrayRegion.c');

const cases = [];
const P=`define class C as\n  pub let int x = 1;\n  pub let int y = 2;\nend\n`;
const H=`fnc look(C c): int { return c.x; }\nfnc bump(mut C c): int { c.x = c.x + 1; return c.x; }\nfnc eat(rebind C c): int { return c.x; }\nfnc eatm(mut C c): int { c.x = c.x + 10; return c.x; }\nfnc eat_and_look(rebind C a, C b): int { return a.x + b.y; }\n`;
const program = (pre, body) => P + H + pre + `fnc main(): int {\n${body}\n}\n`;
/** Runs and exits with `value`. */
const ok = (name, body, value, pre = '') => cases.push({ name, source: program(pre, body), value });
/** Is rejected with a message that matches `error`. */
const no = (name, body, error, pre = '') => cases.push({ name, source: program(pre, body), error });
const C = 'let mut C c = new C();\n';

// receiving parameters
ok('eat',C+'return eat(take! c);',1);
ok('eat-rt',C+'return eat(rt take c);',1);
ok('eat-lend',C+'let int k = eat(c);\nreturn k + c.y;',3);
ok('eatm-take',C+'return eatm(take! c);',11);
ok('eatm-lend',C+'let int k = eatm(borrow! mut c);\nreturn k + c.x;',22);
ok('eat-fresh','return eat(new C());',1);
no('use-after',C+'let int k = eat(take! c);\nreturn k + c.x;','move');
no('twice',C+'let int k = eat(take! c);\nreturn k + eat(take! c);','move');
no('eat-then-lend',C+'return eat_and_look(take! c, c);','move');
no('lend-then-eat',C+'return eat_and_look2(c, take! c);','E_BORROW: .c. cannot be given away','fnc eat_and_look2(C a, rebind C b): int { return a.x + b.y; }\n');
no('plain-take',C+'return look(take! c);','E_OWNERSHIP: parameter .c. only reads');
no('write-rebind','return 0;','through shared class borrow','fnc w(rebind C c): int { c.x = 3; return c.x; }\n');
ok('keeps',C+'return keep(take! c);',1,'fnc keep(rebind C c): int { let mut C d = take! c; return d.x; }\n');
no('keeps-lend',C+'return keep(c);','ownership','fnc keep(rebind C c): int { let mut C d = take! c; return d.x; }\n');
no('kept-rebind-write','return 0;','let mut|mutat','fnc keep(rebind C c): int { c.x = 4; let mut C d = take! c; return d.x; }\n');
ok('keeps-mut',C+'return keep(take! c);',7,'fnc keep(mut C c): int { c.x = 7; let mut C d = take! c; return d.x; }\n');
ok('take-in-branch',C+'let int k = 0;\nif (c.y == 2) { set k <- eat(take! c); } else { set k <- 5; }\nreturn k;',1);
no('take-in-branch-use',C+'let int k = 0;\nif (c.y == 2) { set k <- eat(take! c); } else { set k <- 5; }\nreturn k + c.x;','move');
no('take-in-loop',C+'let int k = 0;\nfor (let int i = 0; i < 3; set i <- i + 1) { set k <- k + eat(take! c); }\nreturn k;','outer owners|moved');
// a loop may move an outer owner if no iteration can follow (atto-spec decision 2027-01-01)
ok('take-then-break',C+'let int k = 0;\nwhile k < 5 do set k <- k + 1; if k > 2 do set k <- k + eat(take! c) * 10; break; fi done\nreturn k;',13);
ok('take-then-always-break',C+'let int k = 0;\nwhile k < 5 do set k <- k + eat(take! c); break; done\nreturn k;',1);
ok('take-then-break-for',C+'let int k = 0;\nfor (let int i = 0; i < 5; set i <- i + 1) { if (i == 2) { set k <- i + eat(take! c) * 10; break; } }\nreturn k;',12);
ok('take-then-return',C+'let int k = 0;\nwhile k < 5 do set k <- k + 1; if k > 2 do return k * 10 + eat(take! c); fi done\nreturn look(c);',31);
ok('take-then-both-breaks',C+'let int k = 0;\nwhile k < 5 do while k < 9 do set k <- k + eat(take! c); break; done break; done\nreturn k;',1);
no('take-then-break-use',C+'let int k = 0;\nwhile k < 5 do set k <- k + 1; if k > 2 do set k <- k + eat(take! c); break; fi done\nreturn k + look(c);','move');
no('take-then-break-for-use',C+'let int k = 0;\nfor (let int i = 0; i < 5; set i <- i + 1) { if (i == 2) { set k <- eat(take! c); break; } }\nreturn k + look(c);','move');
no('take-then-continue',C+'let int k = 0;\nwhile k < 5 do set k <- k + 1; if k > 2 do set k <- k + eat(take! c); continue; fi done\nreturn k;','.c. was moved');
no('take-then-inner-break',C+'let int k = 0;\nwhile k < 5 do while k < 9 do set k <- k + eat(take! c); break; done set k <- k + 1; done\nreturn k;','.c. was moved');
ok('take-inner-loop','let int k = 0;\nfor (let int i = 0; i < 3; set i <- i + 1) { let mut C c = new C(); set k <- k + eatm(take! c); }\nreturn k;',33);
no('take-incoming','return 0;','owner|borrow','fnc f(C c): int { return eat(take! c); }\n');
ok('name-first',C+'return nf(take! c);',1,'fnc nf(rebind c: C): int { return c.x; }\n');
// methods: the body decides whether the receiver is written
const Writers = `define class M as
  pub let int x = 1;
  pub let mut Array<int> a = new Array<int>();
  pub fnc get(): int { return self.x; }
  pub fnc inc(): int { self.x = self.x + 1; return self.x; }
  pub fnc twice(): int { self.inc(); return inc(); }
  pub fnc thrice(): int { let int k = 0; if self.x > 0 then set k <- self.twice(); fi return k + self.inc(); }
  pub fnc push(int n): int { self.a.add(n); return self.a.get(0) + self.x; }
  pub fnc spelled(mut self): int { self.x = self.x + 5; return self.x; }
  pub fnc calls_spelled(): int { return self.spelled(); }
  pub fnc reads_self(self): int { return self.x; }
end
`;
const m = 'let mut M m = new M();\n';
ok('method-writes',m+'return m.inc() + m.x;',4,Writers);
ok('method-writes-through-methods',m+'return m.thrice() + m.get();',11,Writers);
ok('method-writes-array-field',m+'m.push(4);\nreturn m.push(5);',5,Writers);
ok('method-calls-spelled-writer',m+'return m.calls_spelled();',6,Writers);
ok('method-through-write-loan',m+'val w = borrow! mut m;\nlet int k = w.inc();\nset k <- k + w.inc();\nreturn k + m.get();',8,Writers);
ok('reading-method-through-read-loan',m+'val v = borrow! m;\nreturn v.get() + v.reads_self() + m.get();',3,Writers);
ok('reading-method-of-let','let M m = new M();\nreturn m.get();',1,Writers);
no('writing-method-of-let','let M m = new M();\nreturn m.inc();','mut|exclusive',Writers);
no('writing-method-through-read-loan',m+'val v = borrow! m;\nreturn v.twice();','cannot mutably reborrow',Writers);
no('writing-method-while-read',m+'val v = borrow! m;\nlet int k = m.inc();\nreturn k + v.x;','borrow',Writers);
no('writing-method-while-written',m+'val w = borrow! mut m;\nlet int k = m.get();\nreturn k + w.inc();','borrow',Writers);
no('writing-method-of-read-formal','return 0;','reborrow|borrow',Writers+'fnc f(M m): int { return m.inc(); }\n');
no('spelled-self-writes','return 0;','through shared class borrow','define class S as\n  pub let int x = 1;\n  pub fnc f(self): int { self.x = 2; return self.x; }\nend\n');
no('spelled-self-calls-writer','return 0;','borrow','define class S as\n  pub let int x = 1;\n  pub fnc g(): int { self.x = 2; return self.x; }\n  pub fnc f(self): int { return self.g(); }\nend\n');
// named loans
ok('read',C+'val v = borrow! c;\nreturn v.x + c.x;',2);
ok('read-typed',C+'val C v = borrow! c;\nreturn v.x;',1);
ok('const',C+'const v = borrow! c;\nreturn v.x;',1);
ok('two-reads',C+'val v = borrow! c;\nval w = borrow! c;\nreturn v.x + w.y;',3);
ok('write',C+'val w = borrow! mut c;\nw.x = 4;\nreturn w.x;',4);
ok('write-then-owner',C+'val w = borrow! mut c;\nw.x = 4;\nc.x = c.x + 1;\nreturn c.x;',5);
ok('read-then-write',C+'val v = borrow! c;\nlet int k = v.x;\nc.x = 9;\nreturn k + c.x;',10);
ok('read-then-move',C+'val v = borrow! c;\nlet int k = v.x;\nlet mut C d = take! c;\nreturn k + d.x;',2);
no('owner-read',C+'val w = borrow! mut c;\nreturn c.x + w.x;','borrow');
no('owner-write',C+'val v = borrow! c;\nc.x = 9;\nreturn v.x;','borrow');
no('move-under',C+'val v = borrow! c;\nlet mut C d = take! c;\nreturn v.x + d.x;','E_BORROW: .c. cannot be given away');
no('write-under-read',C+'val v = borrow! c;\nval w = borrow! mut c;\nreturn v.x + w.x;','borrow');
no('two-writes',C+'val v = borrow! mut c;\nval w = borrow! mut c;\nreturn v.x + w.x;','borrow');
no('write-through-read',C+'val v = borrow! c;\nv.x = 3;\nreturn v.x;','shared class borrow');
no('take-loan',C+'val v = borrow! c;\nreturn eat(take! v);','owner');
no('move-loan',C+'val v = borrow! c;\nlet mut C d = take! v;\nreturn d.x;','owner|borrow');
no('eat-under',C+'val v = borrow! c;\nlet int k = eat(take! c);\nreturn k + v.x;','E_BORROW: .c. cannot be given away');
no('return-loan','return 0;','owner|borrow|transfer','fnc leak(): C { let mut C c = new C(); val v = borrow! c; return v; }\n');
no('immutable-owner','let C c = new C();\nval w = borrow! mut c;\nw.x = 2;\nreturn w.x;','immutable owner');
ok('lend-loan',C+'val v = borrow! c;\nreturn look(v) + look(v) + v.y;',4);
ok('lend-write-loan',C+'val w = borrow! mut c;\nlet int k = bump(borrow! mut w);\nreturn k + w.x;',4);
no('lend-read-as-write',C+'val v = borrow! c;\nreturn bump(borrow! mut v);','shared|mutabl');
ok('reborrow',C+'val v = borrow! c;\nval w = borrow! v;\nreturn w.x + v.x;',2);
ok('reborrow-last',C+'val v = borrow! c;\nval w = borrow! v;\nlet int k = w.x;\nc.x = 5;\nreturn k + c.x;',6);
no('reborrow-holds',C+'val v = borrow! c;\nval w = borrow! v;\nc.x = 5;\nreturn w.x;','borrow');
ok('write-reborrow',C+'val v = borrow! mut c;\nval w = borrow! mut v;\nw.x = 6;\nv.y = 7;\nreturn c.x + c.y;',13);
no('write-reborrow-conflict',C+'val v = borrow! mut c;\nval w = borrow! mut v;\nv.y = 7;\nw.x = 6;\nreturn c.x + c.y;','borrow');
ok('param-loan',C+'return p(c);',3,'fnc p(C c): int { val v = borrow! c; return v.x + c.y; }\n');
ok('param-write-loan',C+'let int k = p(borrow! mut c);\nreturn k + c.x;',16,'fnc p(mut C c): int { val w = borrow! mut c; w.x = 8; return c.x; }\n');
no('param-escalate','return 0;','shared|mutabl','fnc p(C c): int { val w = borrow! mut c; w.x = 8; return 1; }\n');
// flow
const iff='if (c.y == 2)';
ok('arm-own',C+'let int k = 0;\n'+iff+' { val w = borrow! mut c; w.x = 3; set k <- w.x; } else { c.x = 4; }\nreturn k + c.x;',6);
ok('arm-last-use',C+'val v = borrow! c;\nlet int k = 0;\nif (k == 0) { set k <- v.x; c.x = 5; } else { c.x = 6; }\nreturn k + c.x;',6);
ok('other-arm',C+'val v = borrow! c;\nlet int k = 0;\nif (k == 0) { set k <- v.x; } else { c.x = 6; }\nreturn k + c.x;',2);
no('arm-write-used-after',C+'val v = borrow! c;\nlet int k = 0;\nif (k == 0) { c.x = 5; }\nreturn k + v.x;','borrow');
ok('return-arm',C+'val w = borrow! mut c;\nif (w.y == 2) { return c.x + 40; } else { w.x = 3; }\nreturn c.x;',41);
ok('loop-inner',C+'let int k = 0;\nfor (let int i = 0; i < 3; set i <- i + 1) { val w = borrow! mut c; w.x = w.x + 1; set k <- k + c.x; }\nreturn k;',9);
no('loop-outer',C+'let int k = 0;\nval v = borrow! c;\nfor (let int i = 0; i < 3; set i <- i + 1) { set k <- k + v.x; c.x = 2; }\nreturn k;','borrow');
ok('loop-outer-read',C+'let int k = 0;\nval v = borrow! c;\nfor (let int i = 0; i < 3; set i <- i + 1) { set k <- k + v.x + c.y; }\nc.x = 5;\nreturn k + c.x;',14);
ok('loop-break',C+'let int k = 0;\nwhile (true) { val w = borrow! mut c; w.x = w.x + 1; if (w.x > 4) { break; } set k <- k + w.x; }\nreturn k + c.x;',14);
ok('loop-continue',C+'let int k = 0;\nfor (let int i = 0; i < 4; set i <- i + 1) { val w = borrow! mut c; if (i == 1) { continue; } w.x = w.x + 1; set k <- k + w.x; }\nreturn k + c.x;',13);
// a jump still needs the loans of the code it leads to, and only those
const W = C + 'let int k = 0;\nlet int n = 0;\nval w = borrow! mut c;\n';
ok('continue-then-return',W+'while (n < 2) { set n <- n + 1; if (n == 1) { continue; } else { w.x = w.x + 2; } set k <- k + 1; return k + c.x; }\nreturn k;',4);
ok('break-ends-loan',W+'while (n < 5) { set n <- n + 1; if (n == 3) { c.x = c.x + 10; break; } w.x = w.x + 1; }\nreturn c.x;',13);
ok('index-break-ends-loan',W+'for (let int i = 0; i < 5; set i <- i + 1) { if (i == 3) { c.x = c.x + 10; break; } w.x = w.x + 1; }\nreturn c.x;',14);
ok('index-loop-runs-out',W+'for (let int i = 0; i < 2; set i <- i + 1) { if (i == 3) { c.x = c.x + 10; break; } w.x = w.x + 1; }\nc.x = c.x + 1;\nreturn c.x;',4);
no('continue-needs-loan',W+'while (n < 2) { set n <- n + 1; if (n == 1) { c.x = 5; continue; } w.x = w.x + 2; return w.x; }\nreturn k;','E_BORROW|loan');
no('break-needs-loan',W+'while (n < 5) { set n <- n + 1; if (n == 3) { c.x = c.x + 10; break; } w.x = w.x + 1; }\nreturn w.x;','E_BORROW|loan');
no('inner-break-needs-loan',W+'while (n < 2) { set n <- n + 1; for (let int i = 0; i < 3; set i <- i + 1) { if (i == 1) { c.x = 9; break; } w.x = w.x + 1; } }\nreturn c.x;','E_BORROW|loan');
no('loop-held',C+'let int k = 0;\nfor (let int i = 0; i < 2; set i <- i + 1) { val v = borrow! c; c.x = 3; set k <- k + v.x; }\nreturn k;','borrow');
ok('two-loops-same-name',C+'let int k = 0;\nfor (let int i = 0; i < 2; set i <- i + 1) { val v = borrow! c; set k <- k + v.x; }\nc.x = 5;\nfor (let int j = 0; j < 2; set j <- j + 1) { val v = borrow! c; set k <- k + v.x; }\nreturn k;',12);
no('defer-holds',C+'val v = borrow! c;\ndefer look(v);\nc.x = 5;\nreturn c.x;','borrow|defer');
// methods, nested values and arrays
const M='define class B as\n  pub let int n = 1;\n  pub get(): int { return self.n; }\n  pub inc(mut self)(): int { self.n = self.n + 1; return self.n; }\nend\n';
ok('method-read','let mut B b = new B();\nval v = borrow! b;\nlet int k = v.get();\nreturn k + b.get();',2,M);
ok('method-write','let mut B b = new B();\nval w = borrow! mut b;\nlet int k = w.inc();\nreturn k + b.get();',4,M);
no('method-write-read-loan','let mut B b = new B();\nval v = borrow! b;\nreturn v.inc();','shared|mutabl|borrow',M);
no('method-owner-under','let mut B b = new B();\nval v = borrow! b;\nlet int k = b.inc();\nreturn k + v.get();','borrow',M);
const A='define class L as\n  pub let int n = 3;\n  pub let mut Array<int> xs = new Array<int>();\nend\nfnc size(L l): int { return l.xs.size + l.n; }\nfnc put(mut L l, int v): void { l.xs.add(v); }\nfnc gulp(rebind L l): int { return l.xs.size; }\n';
ok('array-read','let mut L l = new L();\nl.xs.add(7);\nval v = borrow! l;\nreturn v.xs.size + v.xs.get(0) + size(v);',12,A);
ok('array-write','let mut L l = new L();\nval w = borrow! mut l;\nw.xs.add(7);\nput(borrow! mut w, 8);\nreturn l.xs.size + l.xs.get(1);',10,A);
ok('array-take','let mut L l = new L();\nl.xs.add(7);\nreturn gulp(take! l);',1,A);
ok('array-take-loop','let int k = 0;\nfor (let int i = 0; i < 50; set i <- i + 1) { let mut L l = make(i); set k <- k + gulp(take! l); }\nreturn k;',50,A+'fnc make(int i): L { let mut L l = new L(); l.xs.add(i); return l; }\n');
no('array-owner-under','let mut L l = new L();\nval v = borrow! l;\nl.xs.add(7);\nreturn v.xs.size;','loan|borrow',A);
const N='define class I as\n  pub final int a = 5;\nend\ndefine class O as\n  pub val I i;\n  pub final int b = 6;\nend\n';
// a class field that holds another class has no layout here, with or without a loan
no('nested-read','let mut I i = new I();\nlet mut O o = new O(take! i);\nval v = borrow! o;\nreturn v.i.a + v.b;','constructor argument',N);
ok('eatm-fresh','return eatm(new C());',11);
ok('look-fresh','return look(new C());',1);
ok('keep-fresh','return keep(new C());',1,'fnc keep(rebind C c): int { let mut C d = take! c; return d.x; }\n');
ok('keep-branch',C+'return keep(take! c, 3);',6,'fnc keep(mut C c, int n): int { if (n > 2) { let mut C d = take! c; d.x = d.x + 5; return d.x; } return c.y; }\n');
const MAKE='fnc make(int n): C { let mut C c = new C(); c.x = n; return c; }\n', KEEP='fnc keep(rebind C c): int { let mut C d = take! c; return d.x; }\n';
ok('eat-made','return eat(make(7));',7,MAKE);
ok('eatm-made','return eatm(make(7));',17,MAKE);
ok('keep-made','return keep(make(7)) + keep(make(4));',11,MAKE+KEEP);
ok('keep-made-loop','let mut int s = 0;\nfor (let int i = 0; i < 5; set i <- i + 1) { set s <- s + keep(make(i)); }\nreturn s;',10,MAKE+KEEP);
no('made-wrong-class','return keep(other());','.',KEEP+'define class Q as\n  pub let int x = 1;\nend\nfnc other(): Q { let mut Q q = new Q(); return q; }\n');
const K='define class K as\n  pub let int n = 3;\n  pub eat(rebind C c): int { return c.x + self.n; }\n  pub keep(rebind C c): int { let mut C d = take! c; return d.x + d.y + self.n; }\nend\n', NK='let mut K k = new K();\n';
ok('method-eat-fresh',NK+'return k.eat(new C());',4,K);
ok('method-keep-fresh',NK+'return k.keep(new C());',6,K);
ok('method-keep-take',NK+C+'return k.keep(take! c);',6,K);
ok('method-eat-lend',NK+C+'let int a = k.eat(c);\nreturn a + c.y;',6,K);
no('method-keep-lend',NK+C+'return k.keep(c);','explicit take!',K);
no('method-keep-use',NK+C+'let int a = k.keep(take! c);\nreturn a + c.y;','move',K);
ok('inferred-owner','let mut c = new C();\nval w = borrow! mut c;\nw.x = 9;\nreturn c.x;',9);
ok('inferred-owner-take','let mut c = new C();\nreturn keep(take! c);',1,KEEP);
no('keep-twice','return 0;','move','fnc keep(rebind C c): int { let mut C d = take! c; return d.x + c.x; }\n');
ok('give-back',C+'let mut C d = back(take! c);\nreturn d.x + d.y;',11,'fnc back(mut C c): C { c.x = 9; return c; }\n');
no('give-back-use',C+'let mut C d = back(take! c);\nreturn d.x + c.y;','move','fnc back(mut C c): C { c.x = 9; return c; }\n');
no('give-back-lend',C+'let mut C d = back(c);\nreturn d.x;','ownership|borrow','fnc back(rebind C c): C { return c; }\n');
ok('pass-on',C+'return first(take! c);',1,'fnc first(rebind C c): int { return eat(take! c); }\n');
no('keep-array','return 0;','without arrays',A+'fnc hold(rebind L l): int { let mut L m = take! l; return m.n; }\n');
// `borrow! c` lends to a `mut` parameter for writing, as `borrow! mut c` does
const MIX='fnc mix(mut C a, C b): int { a.x = a.x + b.x; return a.x; }\n';
ok('mut-lend',C+'let int k = bump(borrow! c);\nreturn k * 10 + c.x;',22);
ok('mut-lend-spellings',C+'bump(borrow! c);\nbump(borrow! mut c);\nreturn c.x;',3);
ok('mut-lend-inferred',C+'val k = bump(borrow! c);\nreturn k;',2);
ok('mut-lend-named',C+'val k = add(k: 5, c: borrow! c);\nreturn k + c.x;',12,'fnc add(mut C c, int k): int { c.x = c.x + k; return c.x; }\n');
ok('mut-lend-on',C+'return on(borrow! c) + c.x;',6,'fnc on(mut C c): int { bump(borrow! c); return bump(c); }\n');
ok('mut-lend-two',C+'let mut C d = new C();\nreturn mix(borrow! c, borrow! d) + c.x + d.x;',5,MIX);
ok('mut-lend-method',C+'let mut G g = new G();\nreturn g.eat(borrow! c) + c.x;',12,'define class G as\n  pub eat(self, mut C c): int { c.x = 6; return c.x; }\nend\n');
ok('mut-lend-array','let mut Array<int> a = new Array<int>();\npush(borrow! a);\npush(borrow! mut a);\nreturn a.size;',2,'fnc push(mut Array<int> a): void { a.add(4); return; }\n');
// The result has no name, and the later argument must see the write.
ok('mut-lend-temporary',C+'return copied(borrow! c).plus(c.x);',99,'define class G as\n  pub let int n = 9;\n  pub plus(int k): int { return self.n * 10 + k; }\nend\nfnc copied(mut C c): G { c.x = 9; return new G(); }\n');
ok('plain-lend-shares',C+'return both(borrow! c, borrow! c);',3,'fnc both(C a, C b): int { return a.x + b.y; }\n');
no('mut-lend-const','const c = new C();\nreturn bump(borrow! c);','cannot mutably borrow immutable owner');
no('mut-lend-let','let C c = new C();\nreturn bump(borrow! c);','cannot mutably borrow immutable owner');
no('mut-lend-readonly','return 0;','cannot mutably reborrow shared','fnc f(C c): int { return bump(borrow! c); }\n');
no('mut-lend-alias',C+'return mix(borrow! c, c);','conflicting active native borrow',MIX);
no('mut-lend-alias-first',C+'return xim(borrow! c, borrow! c);','conflicting active native borrow','fnc xim(C a, mut C b): int { return a.x; }\n');
no('mut-lend-field',C+'return add(borrow! c, c.x);','conflicts with active mutable borrow','fnc add(mut C c, int k): int { return k; }\n');
no('mut-lend-lent',C+'val v = borrow! c;\nlet int k = bump(borrow! c);\nreturn k + v.x;','conflicting active native borrow');
no('mut-lend-moved',C+'let int k = eat(take! c);\nreturn k + bump(borrow! c);','move');
no('mut-lend-kept',C+'return keeps(borrow! c);','explicit take!','fnc keeps(mut C c): int { let mut C d = take! c; return d.x; }\n');
no('mut-lend-rebind',C+'return eat(borrow! mut c);','borrow mode does not match');
// not classes: still refused, never silently accepted
no('scalar-loan','let int n = 3;\nval r = borrow! n;\nreturn r;','borrow|type');
no('let-loan',C+'let v = borrow! c;\nreturn v.x;','requires a val or const binding');
no('shadow',C+'val v = borrow! c;\nif (v.x == 1) { val v = borrow! c; return v.x; }\nreturn v.x;','shadow');

const run = (file, args) => new Promise(done =>
  execFile(file, args, { timeout: 60_000, maxBuffer: 1 << 26 }, (error, stdout, stderr) =>
    done({ status: error ? error.code ?? error.signal : 0, stdout, stderr })));

async function check(dir, { name, source, value, error }) {
  const file = join(dir, `${name}.atto`);
  writeFileSync(file, source);
  const compiled = await run(compiler, [file]);
  if (error !== undefined) {
    if (compiled.status === 0) return 'was accepted';
    if (compiled.stdout !== '') return 'printed IR for a rejected program';
    return new RegExp(error).test(compiled.stderr) ? null : `wrong error: ${compiled.stderr.trim()}`;
  }
  if (compiled.status !== 0) return `was rejected: ${compiled.stderr.trim()}`;
  const ir = join(dir, `${name}.ll`), binary = join(dir, `${name}.bin`);
  writeFileSync(ir, compiled.stdout);
  const arrays = compiled.stdout.includes('@oreslang_int_array_') ? ['-x', 'c', runtime, '-I', sources] : [];
  const linked = await run(clang, ['-O1', '-Wno-override-module', '-x', 'ir', ir, ...arrays, '-o', binary]);
  if (linked.status !== 0) return `did not link: ${linked.stderr.trim()}`;
  const ran = await run(binary, []);
  return ran.status === value ? null : `exited with ${ran.status}, not ${value}`;
}

const dir = mkdtempSync(join(tmpdir(), 'named-class-loans-'));
let failed = 0;
try {
  const waiting = [...cases];
  await Promise.all(Array.from({ length: 4 }, async () => {
    for (let next; (next = waiting.shift());) {
      const problem = await check(dir, next);
      if (!problem) continue;
      ++failed;
      console.error(`FAIL ${next.name}: ${problem}`);
    }
  }));
} finally {
  rmSync(dir, { recursive: true, force: true });
}
console.log(`named_class_loans: ${cases.length - failed} of ${cases.length} passed`);
process.exitCode = failed ? 1 : 0;
