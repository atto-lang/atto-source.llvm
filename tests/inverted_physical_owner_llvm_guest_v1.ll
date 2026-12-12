@.field.id = private unnamed_addr constant [3 x i8] c"id\00", align 1

declare i32 @atto_inverted_owner_acquire_write_v1(
    i64, i64, ptr, i64, ptr, ptr, ptr, ptr, ptr)
declare i32 @atto_inverted_owner_release_v1(i64)

define i64 @atto_owner_guest_roundtrip(i64 %owner, i64 %generation) {
entry:
  %token.slot = alloca i64, align 8
  %cell.slot = alloca ptr, align 8
  %width.slot = alloca i64, align 8
  %extent.slot = alloca i64, align 8
  %actual.generation.slot = alloca i64, align 8
  store i64 0, ptr %token.slot, align 8
  store ptr null, ptr %cell.slot, align 8
  store i64 0, ptr %width.slot, align 8
  store i64 0, ptr %extent.slot, align 8
  store i64 0, ptr %actual.generation.slot, align 8
  %status = call i32 @atto_inverted_owner_acquire_write_v1(
      i64 %owner, i64 0, ptr @.field.id, i64 %generation,
      ptr %token.slot, ptr %cell.slot, ptr %width.slot,
      ptr %extent.slot, ptr %actual.generation.slot)
  %acquired = icmp eq i32 %status, 0
  br i1 %acquired, label %lease.acquired, label %acquire.failed

acquire.failed:
  %acquire.error = sext i32 %status to i64
  %acquire.result = sub i64 -1000, %acquire.error
  ret i64 %acquire.result

lease.acquired:
  %width = load i64, ptr %width.slot, align 8
  %width.ok = icmp eq i64 %width, 8
  %extent = load i64, ptr %extent.slot, align 8
  %extent.ok = icmp uge i64 %extent, 8
  %metadata.ok = and i1 %width.ok, %extent.ok
  br i1 %metadata.ok, label %cell.access, label %metadata.failed

metadata.failed:
  %bad.token = load i64, ptr %token.slot, align 8
  %bad.release = call i32 @atto_inverted_owner_release_v1(i64 %bad.token)
  ret i64 -2000

cell.access:
  %cell = load ptr, ptr %cell.slot, align 8
  %token = load i64, ptr %token.slot, align 8
  store i64 42, ptr %cell, align 8
  %read.back = load i64, ptr %cell, align 8
  %release.status = call i32 @atto_inverted_owner_release_v1(i64 %token)
  %released = icmp eq i32 %release.status, 0
  br i1 %released, label %success, label %release.failed

release.failed:
  ret i64 -3000

success:
  ret i64 %read.back
}
