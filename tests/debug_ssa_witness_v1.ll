; Hand-authored lowering witness, NOT emitted by the Atto compiler.
; The only diagnostic arguments are site ID, primitive tag and full scalar bits.
declare void @debug_emit(i32, i32, i64)
declare i64 @test_operand(i64)
declare { i64, i1 } @llvm.sadd.with.overflow.i64(i64, i64)
declare void @llvm.trap()

define i64 @dbg_nested() {
entry:
  %operand = call i64 @test_operand(i64 20)
  %inner = add i64 %operand, 1
  call void @debug_emit(i32 0, i32 1, i64 %inner)
  %outer = mul i64 %inner, 2
  call void @debug_emit(i32 1, i32 1, i64 %outer)
  ret i64 %outer
}

define i64 @dbg_branch(i32 %condition) {
entry:
  %selected = icmp ne i32 %condition, 0
  br i1 %selected, label %yes, label %no
yes:
  %v = call i64 @test_operand(i64 7)
  call void @debug_emit(i32 3, i32 1, i64 %v)
  br label %done
no:
  br label %done
done:
  %result = phi i64 [ %v, %yes ], [ 42, %no ]
  ret i64 %result
}

define void @dbg_location() {
entry:
  call void @debug_emit(i32 2, i32 3, i64 0)
  ret void
}

define i64 @dbg_checked_add(i64 %a, i64 %b) {
entry:
  %pair = call { i64, i1 } @llvm.sadd.with.overflow.i64(i64 %a, i64 %b)
  %overflow = extractvalue { i64, i1 } %pair, 1
  br i1 %overflow, label %failed, label %ok
failed:
  call void @llvm.trap()
  unreachable
ok:
  %value = extractvalue { i64, i1 } %pair, 0
  call void @debug_emit(i32 4, i32 1, i64 %value)
  ret i64 %value
}

define i32 @dbg_bool(i32 %input) {
entry:
  %boolean = icmp ne i32 %input, 0
  %bits = zext i1 %boolean to i64
  call void @debug_emit(i32 5, i32 2, i64 %bits)
  %result = zext i1 %boolean to i32
  ret i32 %result
}
