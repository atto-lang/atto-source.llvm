; Standalone LLVM reference: status 0=value, 1=overflow, 2=zero divisor.
; Output is unchanged on error. This is not Atto compiler-generated IR.
declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)
declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)
declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)
define i32 @checked(i32 %op, i64 %a, i64 %b, ptr %out) {
entry:
  switch i32 %op, label %invalid [
    i32 0, label %add
    i32 1, label %sub
    i32 2, label %mul
    i32 3, label %neg
    i32 4, label %div
    i32 5, label %rem
  ]
add:
  %ap = call { i64, i1 } @llvm.sadd.with.overflow.i64(i64 %a, i64 %b)
  br label %arith
sub:
  %sp = call { i64, i1 } @llvm.ssub.with.overflow.i64(i64 %a, i64 %b)
  br label %arith
mul:
  %mp = call { i64, i1 } @llvm.smul.with.overflow.i64(i64 %a, i64 %b)
  br label %arith
neg:
  %np = call { i64, i1 } @llvm.ssub.with.overflow.i64(i64 0, i64 %a)
  br label %arith
arith:
  %pair = phi { i64, i1 } [ %ap, %add ], [ %sp, %sub ], [ %mp, %mul ], [ %np, %neg ]
  %overflow = extractvalue { i64, i1 } %pair, 1
  %val = extractvalue { i64, i1 } %pair, 0
  br i1 %overflow, label %bad, label %write
write:
  store i64 %val, ptr %out
  ret i32 0
div:
  %dz = icmp eq i64 %b, 0
  br i1 %dz, label %zero, label %divguard
divguard:
  %dm = icmp eq i64 %a, -9223372036854775808
  %dn = icmp eq i64 %b, -1
  %do = and i1 %dm, %dn
  br i1 %do, label %bad, label %divsafe
divsafe:
  %dv = sdiv i64 %a, %b
  store i64 %dv, ptr %out
  ret i32 0
rem:
  %rz = icmp eq i64 %b, 0
  br i1 %rz, label %zero, label %remguard
remguard:
  %rm = icmp eq i64 %a, -9223372036854775808
  %rn = icmp eq i64 %b, -1
  %ro = and i1 %rm, %rn
  br i1 %ro, label %remzero, label %remsafe
remzero:
  store i64 0, ptr %out
  ret i32 0
remsafe:
  %rv = srem i64 %a, %b
  store i64 %rv, ptr %out
  ret i32 0
bad:
  ret i32 1
zero:
  ret i32 2
invalid:
  ret i32 3
}
