use super::Harness;

// This is the restricted opt-in stack-promoted Pointer<int> profile, not general Pointer<T>.
pub fn run(h: &mut Harness) {
    h.positive("pointer_sum_142",
        "pub fnc main(): int {\n  let mut Pointer<int> p = Pointer.alloc<int>(4);\n  p.write_at(0, 42);\n  p.write_at(1, 100);\n  val int first = p.read_at(0);\n  val int second = p.read_at(1);\n  p.close();\n  return first + second;\n}\n",
        &["--experimental-pointer-int-aot"], 142, true, None);
    h.positive("pointer_inplace_6",
        "pub fnc main(): int {\n  let mut Pointer<int> p = Pointer.alloc<int>(4);\n  p.write_at(0, 2);\n  p.write_at(0, p.read_at(0) * 3);\n  val int first = p.read_at(0);\n  p.close();\n  return first;\n}\n",
        &["--experimental-pointer-int-aot"], 6, true, None);
    h.positive("pointer_last_index_255",
        "pub fnc main(): int {\n  let mut Pointer<int> p = Pointer.alloc<int>(16);\n  p.write_at(15, 255);\n  val int first = p.read_at(15);\n  p.close();\n  return first;\n}\n",
        &["--experimental-pointer-int-aot"], 255, true, None);
    h.positive("pointer_i64_upper_boundary",
        "pub fnc main(): int {\n  let mut Pointer<int> p = Pointer.alloc<int>(1);\n  p.write_at(0, 9223372036854775806 + 1);\n  val int first = p.read_at(0);\n  p.close();\n  return first - 9223372036854775807 + 42;\n}\n",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_i64_lower_boundary",
        "pub fnc main(): int {\n  let mut Pointer<int> p = Pointer.alloc<int>(1);\n  p.write_at(0, -9223372036854775807 - 1);\n  val int first = p.read_at(0);\n  p.close();\n  return first - (-9223372036854775807 - 1) + 42;\n}\n",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_drop_0",
        "pub fnc main(): int {\n  let mut Pointer<int> p = Pointer.alloc<int>(1);\n  p.close();\n  return 0;\n}\n",
        &["--experimental-pointer-int-aot"], 0, true, None);
    h.positive("pointer_singleton_methods_42",
        "pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc<int>(1); p.write(21); val int first = p.read(); p.write(first * 2); val int answer = p.read(); p.close(); return answer; }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_singleton_mixed_indexed_42",
        "pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc<int>(1); p.write_at(0, 21); val int first = p.read(); p.write(first * 2); val int answer = p.read_at(0); p.close(); return answer; }",
        &["--experimental-pointer-int-aot"], 42, true, None);

    h.positive("pointer_initialized_singleton_42",
        "pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(21 * 2); val int result = p.read(); p.close(); return result; }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_region_metadata_42",
        "pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc<int>(4); val int count = p.len(); val int bytes = p.size_bytes(); p.close(); return count + bytes + 6; }",
        &["--experimental-pointer-int-aot"], 42, true, None);

    h.positive("pointer_fill_evaluate_once_42",
        "pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc<int>(3); p.write_at(0, 13); p.fill(p.read_at(0) + 1); val int a = p.read_at(0); val int b = p.read_at(1); val int c = p.read_at(2); p.close(); return a + b + c; }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_swap_distinct_42",
        "pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc<int>(2); p.write_at(0, 7); p.write_at(1, 35); p.swap_at(0, 1); val int a = p.read_at(0); val int b = p.read_at(1); p.close(); return a + b * 1 + (a - 35); }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_swap_self_42",
        "pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(42); p.swap_at(0, 0); val int a = p.read(); p.close(); return a; }",
        &["--experimental-pointer-int-aot"], 42, true, None);

    h.positive("pointer_readonly_implicit_42",
        "fnc inspect(Pointer<int> q): int { return q.read(); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(13); val int a = inspect(p); p.write(29); val int b = inspect(p); p.close(); return a + b; }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_readonly_explicit_42",
        "fnc inspect(Pointer<int> q): int { return q.read(); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(13); val int a = inspect(borrow! p); p.write(29); val int b = inspect(borrow! p); p.close(); return a + b; }",
        &["--experimental-pointer-int-aot"], 42, true, None);

    h.positive("pointer_mutable_implicit_42",
        "fnc update(mut Pointer<int> q): void { q.write(42); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(0); update(borrow! mut p); val int a = p.read(); p.close(); return a; }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_mutable_explicit_42",
        "fnc update(mut Pointer<int> q): void { q.write(42); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(0); update(borrow! mut p); val int a = p.read(); p.close(); return a; }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_mutable_initializes_and_releases_42",
        "fnc update(mut Pointer<int> q): void { q.write(13); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc<int>(1); update(borrow! mut p); val int a = p.read(); p.write(29); val int b = p.read(); p.close(); return a + b; }",
        &["--experimental-pointer-int-aot"], 42, true, None);

    h.positive("mixed_loans_implicit_42",
        "fnc inspect(Pointer<int> q): int { return q.read(); } fnc update(mut Pointer<int> q): void { q.write(29); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(13); val int before = inspect(p); update(borrow! mut p); val int after = inspect(p); p.close(); return before + after; }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("mixed_loans_explicit_reverse_order_42",
        "fnc update(mut Pointer<int> q): void { q.write(29); } fnc inspect(Pointer<int> q): int { return q.read(); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(13); val int before = inspect(borrow! p); update(borrow! mut p); val int after = inspect(borrow! p); p.close(); return before + after; }",
        &["--experimental-pointer-int-aot"], 42, true, None);

    h.positive("pointer_mutable_scalar_argument_42",
        "fnc update(mut Pointer<int> q, int value): void { q.write(value); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(0); update(borrow! mut p, 42); val int a = p.read(); p.close(); return a; }",
        &["--experimental-pointer-int-aot"], 42, true, None);
    h.positive("pointer_mutable_scalar_snapshot_42",
        "fnc inspect(Pointer<int> q): int { return q.read(); } fnc update(mut Pointer<int> q, int value): void { q.write(value); } pub fnc main(): int { let mut Pointer<int> p = Pointer.alloc_value<int>(13); val int a = inspect(p); update(borrow! mut p, a + 16); val int b = inspect(p); p.close(); return a + b; }",
        &["--experimental-pointer-int-aot"], 42, true, None);

}
