; Closed scalar Option<int> success-boundary kernel. Internal model tags only:
; 0=Ok, 1=absence obligation, 2=invalid input (not a guest Result).
; No public Error ABI code, heap handle, allocator, exception, or guest entrypoint.
; The caller must already prove operand ownership, completion and cleanup.
define { i64, i64 } @atto_trap_option_register(i32 %tag, i64 %payload) nounwind memory(none) {
entry:
  %some = icmp eq i32 %tag, 1
  %none = icmp eq i32 %tag, 0
  %absent_or_invalid = select i1 %none, i64 1, i64 2
  %kind = select i1 %some, i64 0, i64 %absent_or_invalid
  %value = select i1 %some, i64 %payload, i64 0
  %part = insertvalue { i64, i64 } zeroinitializer, i64 %kind, 0
  %result = insertvalue { i64, i64 } %part, i64 %value, 1
  ret { i64, i64 } %result
}
