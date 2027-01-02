#ifndef ORES_VM_GUEST_CLAMP_H
#define ORES_VM_GUEST_CLAMP_H

#include <stdint.h>

/* index < limit ? index : 0, without a branch. The asm hides from the compiler what the earlier
 * bounds check proved; otherwise it would delete the clamp as redundant. */
static inline uint64_t ores_vm_clamp(uint64_t index, uint64_t limit) {
#if defined(ORES_VM_TEST_NO_CLAMP) /* test builds only: shows that the tests notice a missing clamp */
  (void)limit;
  return index;
#elif defined(__aarch64__)
  uint64_t out;
  __asm__("cmp %1, %2\n\tcsel %0, %1, xzr, lo" : "=r"(out) : "r"(index), "r"(limit) : "cc");
  return out;
#elif defined(__x86_64__)
  uint64_t mask;
  __asm__("cmpq %2, %1\n\tsbbq %0, %0" : "=r"(mask) : "r"(index), "r"(limit) : "cc");
  __asm__("" : "+r"(mask));
  return index & mask;
#else
#error "no speculative clamp for this architecture"
#endif
}

#endif
