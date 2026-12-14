// Native host refinement pilot for checked-div2-i64.smt2. NOT Atto guest evidence.
// Build with C++20 on GCC/Clang and ASan/UBSan. No production code linked.
#include <bit>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

using I = std::int64_t;
using U = std::uint64_t;
constexpr I min_i = std::numeric_limits<I>::min();
constexpr I max_i = std::numeric_limits<I>::max();

static void check(bool b) { if (!b) throw std::runtime_error("native model mismatch"); }
static I half(I x) { return (x + (x < 0 ? 1 : 0)) >> 1; }
static I rem2(I x) { return x - half(x) * 2; }
static bool checked_negate(I x, I& result) {
    if (x == min_i) return false;
    result = -x;
    return true;
}
static void verify(I x) {
    // Independent native arithmetic reference; divisor 2 cannot overflow.
    check(half(x) == x / 2);
    check(rem2(x) == x % 2);
    I result = 123;
    const bool ok = checked_negate(x, result);
    const __int128 wide = -static_cast<__int128>(x);
    check(ok == (wide >= min_i && wide <= max_i));
    if (ok) check(result == static_cast<I>(wide));
    else check(result == 123);
}
int main() {
    std::uint64_t cases = 0;
    for (I i = 0; i < 1024; ++i) {
        verify(min_i + i); verify(max_i - i); verify(i); verify(-i); cases += 4;
    }
    // Unsigned recurrence is deliberately modulo 2^64.
    U seed = 0xa6ef243e6c34b13fULL;
    for (int i = 0; i < 1000000; ++i) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        verify(std::bit_cast<I>(seed)); ++cases;
    }
    check((-1 >> 1) != -1 / 2); // observable negative control
    std::cout << "native host cases=" << cases << '\n';
}
