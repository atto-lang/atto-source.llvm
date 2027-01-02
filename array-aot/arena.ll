; Private per-invocation storage. References are guest byte offsets, never
; host pointers. Only the entry owns the arena and frees it on every exit.
; Allocation and release are observable, including at -O2 under fault injection.
declare ptr @calloc(i64, i64) nobuiltin
declare void @free(ptr) nobuiltin
declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1 immarg)
declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)
declare { i64, i1 } @llvm.ssub.with.overflow.i64(i64, i64)
declare { i64, i1 } @llvm.smul.with.overflow.i64(i64, i64)

define internal i64 @reserve(ptr %used, i64 %limit, ptr %status, i64 %bytes) {
entry:
  %old = load i64, ptr %used
  %room = sub i64 %limit, %old
  %fits = icmp ule i64 %bytes, %room
  br i1 %fits, label %commit, label %full
commit:
  %new = add i64 %old, %bytes
  store i64 %new, ptr %used
  ret i64 %old
full:
  store i32 3, ptr %status
  ret i64 0
}

; The caller has already checked that count is in [0, limit/8].
define internal i64 @storage(ptr %heap, ptr %used, i64 %limit, ptr %status, i64 %a, i64 %count, i1 %grow) {
entry:
  %header = getelementptr i8, ptr %heap, i64 %a
  %cp = getelementptr i8, ptr %header, i64 8
  %dp = getelementptr i8, ptr %header, i64 16
  %len = load i64, ptr %header
  %cap = load i64, ptr %cp
  %data = load i64, ptr %dp
  %old = shl i64 %cap, 3
  %end = add i64 %data, %old
  %top = load i64, ptr %used
  %tail = icmp eq i64 %end, %top
  %reuse = and i1 %grow, %tail
  %bytes = shl i64 %count, 3
  %short = icmp ult i64 %count, %len
  br i1 %short, label %reject, label %place
reject:
  store i32 3, ptr %status
  ret i64 0
place:
  br i1 %reuse, label %extend, label %relocate
extend:
  %extra = sub i64 %bytes, %old
  %unused = call i64 @reserve(ptr %used, i64 %limit, ptr %status, i64 %extra)
  ret i64 %data
relocate:
  %dest = call i64 @reserve(ptr %used, i64 %limit, ptr %status, i64 %bytes)
  %fault = load i32, ptr %status
  %ok = icmp eq i32 %fault, 0
  br i1 %ok, label %copy, label %exit
copy:
  %srcptr = getelementptr i8, ptr %heap, i64 %data
  %dstptr = getelementptr i8, ptr %heap, i64 %dest
  %size = shl i64 %len, 3
  call void @llvm.memmove.p0.p0.i64(ptr %dstptr, ptr %srcptr, i64 %size, i1 false)
  br label %exit
exit:
  ret i64 %dest
}

; Caller supplies the byte ceiling and one writable result slot. Leave the
; latter untouched on failure. Arithmetic status is separate from user data.
define i32 @atto_array_run(i64 %budget, ptr %result) {
entry:
  %used = alloca i64
  %status = alloca i32
  store i64 0, ptr %used
  store i32 0, ptr %status
  %bad = icmp ugt i64 %budget, 1048576
  %null = icmp eq ptr %result, null
  %denied = or i1 %bad, %null
  br i1 %denied, label %fail, label %make
make:
  %empty = icmp eq i64 %budget, 0
  %size = select i1 %empty, i64 1, i64 %budget
  %arena = call ptr @calloc(i64 1, i64 %size) nobuiltin
  %oom = icmp eq ptr %arena, null
  br i1 %oom, label %fail, label %run
fail:
  ret i32 3
run:
  %value = call i64 @fENTRY(ptr %arena, ptr %used, i64 %budget, ptr %status)
  %code = load i32, ptr %status
  call void @free(ptr %arena) nobuiltin
  %ok = icmp eq i32 %code, 0
  br i1 %ok, label %publish, label %done
publish:
  store i64 %value, ptr %result, align 1
  br label %done
done:
  ret i32 %code
}
