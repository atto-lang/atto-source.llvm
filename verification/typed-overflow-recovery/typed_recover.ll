; Handwritten LLVM reference for a bounded scalar error ABI, not compiler output.
; Status 0 = success (including recovered overflow), 1 = overflow, 2 = divide by zero.
; Public caller supplies valid, disjoint output and trace pointers.
define internal { i32, i64 } @abs_checked(i64 %x) noinline {
entry:
  %bad = icmp eq i64 %x, -9223372036854775808
  br i1 %bad, label %overflow, label %valid
valid:
  %negative = icmp slt i64 %x, 0
  %minus = sub nsw i64 0, %x
  %value = select i1 %negative, i64 %minus, i64 %x
  %ok = insertvalue { i32, i64 } zeroinitializer, i64 %value, 1
  ret { i32, i64 } %ok
overflow:
  ret { i32, i64 } { i32 1, i64 0 }
}

define internal { i32, i64 } @div_checked(i64 %y, i64 %d) noinline {
entry:
  %zero = icmp eq i64 %d, 0
  br i1 %zero, label %dividezero, label %guard
guard:
  %min = icmp eq i64 %y, -9223372036854775808
  %minusone = icmp eq i64 %d, -1
  %bad = and i1 %min, %minusone
  br i1 %bad, label %overflow, label %valid
valid:
  %quotient = sdiv i64 %y, %d
  %ok = insertvalue { i32, i64 } zeroinitializer, i64 %quotient, 1
  ret { i32, i64 } %ok
overflow:
  ret { i32, i64 } { i32 1, i64 0 }
dividezero:
  ret { i32, i64 } { i32 2, i64 0 }
}

define internal { i32, i64 } @abs_helper(i64 %x) noinline {
entry:
  %pair = call { i32, i64 } @abs_checked(i64 %x)
  ret { i32, i64 } %pair
}

define i32 @atto_recover_i64(i64 %x, i64 %y, i64 %d, i64 %fallback, ptr %out, ptr %trace) {
entry:
  %a = call { i32, i64 } @abs_helper(i64 %x)
  %as = extractvalue { i32, i64 } %a, 0
  %aok = icmp eq i32 %as, 0
  br i1 %aok, label %second, label %first_catch
second:
  %b = call { i32, i64 } @div_checked(i64 %y, i64 %d)
  %bs = extractvalue { i32, i64 } %b, 0
  switch i32 %bs, label %propagate [ i32 0, label %normal i32 1, label %second_catch ]
normal:
  %av = extractvalue { i32, i64 } %a, 1
  %bv = extractvalue { i32, i64 } %b, 1
  %greater = icmp sgt i64 %av, %bv
  %value = select i1 %greater, i64 %av, i64 %bv
  br label %commit
first_catch:
  br label %commit
second_catch:
  br label %commit
commit:
  %result = phi i64 [ %value, %normal ], [ %fallback, %first_catch ], [ %fallback, %second_catch ]
  %route = phi i32 [ 7, %normal ], [ 9, %first_catch ], [ 11, %second_catch ]
  store i64 %result, ptr %out, align 8
  store i32 %route, ptr %trace, align 4
  ret i32 0
propagate:
  store i32 3, ptr %trace, align 4
  ret i32 %bs
}
