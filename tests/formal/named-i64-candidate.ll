; Isolated LLVM IR reference candidate. Not emitted by the Atto compiler.
; Status 2 denotes division by zero; failure does not write the output slot.
define i32 @atto_named_i64_candidate(i64 %n, i64 %d, i32 %mod, ptr %out) {
entry:
  %zero = icmp eq i64 %d, 0
  br i1 %zero, label %failure, label %nonzero
failure:
  ret i32 2
nonzero:
  %minusone = icmp eq i64 %d, -1
  br i1 %minusone, label %commit_zero, label %safe
commit_zero:
  store i64 0, ptr %out
  ret i32 0
safe:
  %r = srem i64 %n, %d
  %negative = icmp slt i64 %r, 0
  %positive_divisor = icmp sgt i64 %d, 0
  %added = add i64 %r, %d
  %subtracted = sub i64 %r, %d
  %adjusted = select i1 %positive_divisor, i64 %added, i64 %subtracted
  %normalized = select i1 %negative, i64 %adjusted, i64 %r
  %is_mod = icmp ne i32 %mod, 0
  %value = select i1 %is_mod, i64 %normalized, i64 %r
  store i64 %value, ptr %out
  ret i32 0
}
