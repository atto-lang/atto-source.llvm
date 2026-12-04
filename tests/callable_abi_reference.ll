; Handwritten reference, not Atto compiler output.
target triple = "x86_64-unknown-linux-gnu"

define i64 @direct_answer() {
entry:
  ret i64 42
}

define i64 @capture_add(ptr %env, i64 %arg) {
entry:
  %capture = load i64, ptr %env, align 8
  %result = add i64 %capture, %arg
  ret i64 %result
}

define i64 @capture_sub(ptr %env, i64 %arg) {
entry:
  %capture = load i64, ptr %env, align 8
  %result = sub i64 %capture, %arg
  ret i64 %result
}

define i64 @stack_invoke(ptr %invoke, i64 %capture, i64 %arg) {
entry:
  %env = alloca i64, align 8
  store i64 %capture, ptr %env, align 8
  %result = call i64 %invoke(ptr %env, i64 %arg)
  ret i64 %result
}

declare ptr @malloc(i64)

define ptr @allocation_control() {
entry:
  %p = call ptr @malloc(i64 16)
  ret ptr %p
}
