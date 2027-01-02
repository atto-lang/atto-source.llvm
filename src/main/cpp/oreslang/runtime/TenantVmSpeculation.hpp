#pragma once
// For host code that indexes host memory with a number a guest chose.
//
// The bounds check before such an index is a branch, and a CPU can run past it before it resolves. The
// host then reads host memory at an address the guest picked, which can leak through the cache to any
// tenant. clamp_index() makes the index itself depend on the comparison, as data. The branch still
// decides the result; the clamp holds when the branch is predicted wrongly.
//
// tools/tenant-vm/guest_speculation.h is the same idea for the code guests run.
#include <cstdint>

namespace oreslang::runtime::vm::internal {

// index < limit ? index : 0, without a branch. The asm hides the result from the optimizer, which
// would otherwise delete the clamp, because the check before it proved it redundant.
inline std::uint64_t clamp_index(std::uint64_t index, std::uint64_t limit) noexcept {
#if defined(ORES_VM_TEST_NO_CLAMP) // test builds only: shows that the test notices a missing clamp
    (void)limit;
    return index;
#elif defined(__aarch64__)
    std::uint64_t out;
    // CSDB: without it, an Arm CPU may predict the select as well.
    __asm__("cmp %1, %2\n\tcsel %0, %1, xzr, lo\n\thint #20" : "=r"(out) : "r"(index), "r"(limit) : "cc");
    return out;
#elif defined(__x86_64__)
    std::uint64_t mask;
    __asm__("cmpq %2, %1\n\tsbbq %0, %0" : "=r"(mask) : "r"(index), "r"(limit) : "cc");
    __asm__("" : "+r"(mask));
    return index & mask;
#else // branch-free C++, but no promise about what the CPU does with it
    __asm__("" : "+r"(index));
    std::uint64_t mask = std::uint64_t{0} - static_cast<std::uint64_t>(index < limit);
    __asm__("" : "+r"(mask));
    return index & mask;
#endif
}

// A check on a guest-chosen number. Test builds run on past a failed one, as a CPU that predicted it
// wrongly would, and tell the compiler it passed, which is what it knows after a real one.
#if defined(ORES_VM_TEST_MISPREDICT)
#define ORES_VM_HOST_CHECK(ok) (__builtin_assume(ok), true)
#else
#define ORES_VM_HOST_CHECK(ok) (ok)
#endif

} // namespace oreslang::runtime::vm::internal
