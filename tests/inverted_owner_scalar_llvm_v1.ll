; Trusted leaf routines. The C++ owner lease validates lifetime, kind, width
; and bounds before calling. No synthetic alloca or guessed base pointer.
; Byte storage does not imply a stronger LLVM alignment/noalias contract.
define i64 @atto_owner_load_i64_v1(ptr %cell) {
  %v = load i64, ptr %cell, align 1
  ret i64 %v
}
define void @atto_owner_store_i64_v1(ptr %cell, i64 %bits) {
  store i64 %bits, ptr %cell, align 1
  ret void
}
define i64 @atto_owner_load_bool_v1(ptr %cell) {
  %v = load i8, ptr %cell, align 1
  %bits = zext i8 %v to i64
  ret i64 %bits
}
define void @atto_owner_store_bool_v1(ptr %cell, i64 %bits) {
  %v = trunc i64 %bits to i8
  store i8 %v, ptr %cell, align 1
  ret void
}
define i64 @atto_owner_load_f64_v1(ptr %cell) {
  %v = load double, ptr %cell, align 1
  %bits = bitcast double %v to i64
  ret i64 %bits
}
define void @atto_owner_store_f64_v1(ptr %cell, i64 %bits) {
  %v = bitcast i64 %bits to double
  store double %v, ptr %cell, align 1
  ret void
}
