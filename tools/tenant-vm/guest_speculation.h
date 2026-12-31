/* Keeps lowered Wasm inside its actor's memory when a bounds check is mispredicted.
 *
 * wasm2c guards memory accesses, call_indirect indexes and call_indirect types with branches. A CPU
 * can run past a branch before it resolves, and what it reads then can leak through the cache. Here
 * each index and each call target also depends on a comparison that is data, not control flow. The
 * branch still gives Wasm its trap; the clamp holds when the branch is predicted wrongly.
 *
 * lower_guest.py includes this in the generated C, after wasm2c's macros and before their first use.
 *
 * Not covered: branch target injection into the indirect call itself, return prediction, speculative
 * store bypass of a spilled index, and host code that handles guest values.
 */
#ifndef ORES_VM_GUEST_SPECULATION_H
#define ORES_VM_GUEST_SPECULATION_H

#if WASM_RT_USE_SEGUE_FOR_THIS_MODULE || WABT_BIG_ENDIAN
#error "speculative clamps do not cover this addressing mode"
#endif

/* Arm lets a CPU predict the result of a conditional select, and CSDB forbids using such a prediction.
 * It is expensive: about 10 ns on an Apple M4 Max. Calls get it, because a wrong table index or target
 * leaves the tenant's cage. Memory accesses do not: 32-bit addressing already keeps even a wrong one
 * in the cage, so what a predicted select could expose is another actor of the same tenant. */
#if defined(__aarch64__)
#define ORES_VM_CALL_BARRIER() __asm__("hint #20" /* csdb */ : "+r"(out))
#else
#define ORES_VM_CALL_BARRIER() ((void)0)
#endif

/* index < limit ? index : 0, without a branch. The asm hides from the compiler what the earlier
 * bounds check proved; otherwise it would delete the clamp as redundant. */
static inline u64 ores_vm_clamp(u64 index, u64 limit) {
#if defined(ORES_VM_TEST_NO_CLAMP) /* test builds only: shows that the tests notice a missing clamp */
  (void)limit;
  return index;
#elif defined(__aarch64__)
  u64 out;
  __asm__("cmp %1, %2\n\tcsel %0, %1, xzr, lo" : "=r"(out) : "r"(index), "r"(limit) : "cc");
  return out;
#elif defined(__x86_64__)
  u64 mask;
  __asm__("cmpq %2, %1\n\tsbbq %0, %0" : "=r"(mask) : "r"(index), "r"(limit) : "cc");
  __asm__("" : "+r"(mask));
  return index & mask;
#else
#error "no speculative clamp for this architecture"
#endif
}

/* The whole region: linear memory, then this turn's scratch. A constant, so it cannot itself be a
 * stale or mispredicted load. */
#define ORES_VM_REGION_BYTES ((u64)ORES_VM_MEMORY_BYTES + (u64)ORES_VM_SCRATCH_BYTES)
#define ORES_VM_CLAMP_ADDRESS(addr, n) ores_vm_clamp((addr), ORES_VM_REGION_BYTES - (u64)(n) + 1)

#ifdef MEM_ADDR
#undef MEM_ADDR
#define MEM_ADDR(mem, addr, n) (&((mem)->data[ORES_VM_CLAMP_ADDRESS(addr, n)]))
#else /* wabt 1.0.34 and older index memory directly in these two */
#undef DEFINE_LOAD
#define DEFINE_LOAD(name, t1, t2, t3, force_read)                                            \
  static inline t3 name(wasm_rt_memory_t* mem, u64 addr) {                                   \
    MEMCHECK(mem, addr, t1);                                                                 \
    t1 result;                                                                               \
    wasm_rt_memcpy(&result, &mem->data[ORES_VM_CLAMP_ADDRESS(addr, sizeof(t1))], sizeof(t1)); \
    force_read(result);                                                                      \
    return (t3)(t2)result;                                                                   \
  }
#undef DEFINE_STORE
#define DEFINE_STORE(name, t1, t2)                                                            \
  static inline void name(wasm_rt_memory_t* mem, u64 addr, t2 value) {                        \
    MEMCHECK(mem, addr, t1);                                                                  \
    t1 wrapped = (t1)value;                                                                   \
    wasm_rt_memcpy(&mem->data[ORES_VM_CLAMP_ADDRESS(addr, sizeof(t1))], &wrapped, sizeof(t1)); \
  }
#endif
#ifdef MEM_ADDR_MEMOP
#undef MEM_ADDR_MEMOP
#if WASM_RT_USE_LOCAL_MEMORY_BASE_SIZE_FOR_THIS_MODULE
#define MEM_ADDR_MEMOP(mem, addr, n) (&wasm_rt_local_memory_base[ORES_VM_CLAMP_ADDRESS(addr, n)])
#else
#define MEM_ADDR_MEMOP(mem, addr, n) MEM_ADDR(mem, addr, n)
#endif
#endif

/* Test builds only: run on past a failed check, as a CPU that predicted it wrongly would. The compiler
 * is told the check passed, which is what it knows after a real one, so a clamp it would have deleted
 * or weakened there is deleted or weakened here too. */
#if defined(ORES_VM_TEST_MISPREDICT)
#define ORES_VM_CHECK(ok) __builtin_assume(ok)
#undef MEMCHECK_DEFAULT32
#define MEMCHECK_DEFAULT32(mem, bytes, a, t) ORES_VM_CHECK((a) + (u64)sizeof(t) <= ORES_VM_REGION_BYTES);
#undef RANGE_CHECK
#define RANGE_CHECK(mem, offset, len) ORES_VM_CHECK((u64)(offset) + (u64)(len) <= ORES_VM_REGION_BYTES)
#else
#define ORES_VM_CHECK(ok) do { if (UNLIKELY(!(ok))) TRAP(CALL_INDIRECT); } while (0)
#endif

static inline u32 ores_vm_call_slot(const wasm_rt_funcref_table_t* table, u32 index) {
  ORES_VM_CHECK(index < table->size);
  u64 out = ores_vm_clamp(index, ORES_VM_TABLE_SLOTS);
  ORES_VM_CALL_BARRIER();
  return (u32)out;
}

/* The slot's function if its type matches, else null, which no CPU can fetch from. Types are compared
 * by content, as wasm2c does, because equal types can have different addresses. */
static inline wasm_rt_function_ptr_t ores_vm_call_target(const wasm_rt_funcref_table_t* table,
                                                         wasm_rt_func_type_t expected, u32 slot) {
  const wasm_rt_funcref_t* const ref = &table->data[slot];
  if (UNLIKELY(!ref->func || !ref->func_type)) TRAP(CALL_INDIRECT); /* past this lies only page zero */
  u64 want[4], have[4];
  wasm_rt_memcpy(want, expected, sizeof want);
  wasm_rt_memcpy(have, ref->func_type, sizeof have);
  const u64 difference = (want[0] ^ have[0]) | (want[1] ^ have[1]) | (want[2] ^ have[2]) | (want[3] ^ have[3]);
  u64 unproven = difference; /* hidden before the check, after which the compiler knows it is zero */
  __asm__("" : "+r"(unproven));
  ORES_VM_CHECK(difference == 0);
#if defined(ORES_VM_TEST_NO_CLAMP)
  (void)unproven;
  return ref->func;
#else
  uintptr_t out = (uintptr_t)ref->func;
#if defined(__aarch64__)
  __asm__("cmp %1, #0\n\tcsel %0, %0, xzr, eq" : "+r"(out) : "r"(unproven) : "cc");
#else
  u64 mask;
  __asm__("cmpq $1, %1\n\tsbbq %0, %0" : "=r"(mask) : "r"(unproven) : "cc");
  __asm__("" : "+r"(mask));
  out &= mask;
#endif
  ORES_VM_CALL_BARRIER();
#if defined(ORES_VM_TEST_MISPREDICT) /* a CPU would stall here; make that visible as a trap */
  if (!out) TRAP(CALL_INDIRECT);
#endif
  return (wasm_rt_function_ptr_t)out;
#endif
}

/* `x` is a local of the generated function. Clamping it in place also covers the arguments, one of
 * which wasm2c reads from the same table slot. */
#undef CALL_INDIRECT
#define CALL_INDIRECT(table, t, ft, x, ...)          \
  ((x) = ores_vm_call_slot(&(table), (x)),           \
   ((t)ores_vm_call_target(&(table), ft, (x)))(__VA_ARGS__))

#endif
