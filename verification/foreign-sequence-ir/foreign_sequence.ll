; Handwritten LLVM IR reference, not Atto compiler output.
@result = internal global i64 0
@trace = internal global i32 0
@commits = internal global i32 0

define internal { i1, i64 } @checked_abs(i64 %x) {
entry:
  %bad = icmp eq i64 %x, -9223372036854775808
  br i1 %bad, label %failure, label %valid
valid:
  %neg = icmp slt i64 %x, 0
  %minus = sub nsw i64 0, %x
  %mag = select i1 %neg, i64 %minus, i64 %x
  %pair = insertvalue { i1, i64 } { i1 true, i64 0 }, i64 %mag, 1
  ret { i1, i64 } %pair
failure:
  ret { i1, i64 } zeroinitializer
}

define i32 @run_sequence(i64 %a, i64 %b, i64 %prior) {
entry:
  store i64 %prior, ptr @result
  store i32 0, ptr @commits
  store i32 1, ptr @trace
  %first = call { i1, i64 } @checked_abs(i64 %a)
  %ok1 = extractvalue { i1, i64 } %first, 0
  br i1 %ok1, label %second, label %failure
second:
  store i32 12, ptr @trace
  %next = call { i1, i64 } @checked_abs(i64 %b)
  %ok2 = extractvalue { i1, i64 } %next, 0
  br i1 %ok2, label %commit, label %failure
commit:
  %x = extractvalue { i1, i64 } %first, 1
  %y = extractvalue { i1, i64 } %next, 1
  %greater = icmp sgt i64 %x, %y
  %max = select i1 %greater, i64 %x, i64 %y
  store i64 %max, ptr @result
  store i32 1, ptr @commits
  ret i32 1
failure:
  ret i32 0
}

define i64 @sequence_output() {
  %v = load i64, ptr @result
  ret i64 %v
}
define i32 @sequence_trace() {
  %v = load i32, ptr @trace
  ret i32 %v
}
define i32 @sequence_commits() {
  %v = load i32, ptr @commits
  ret i32 %v
}
