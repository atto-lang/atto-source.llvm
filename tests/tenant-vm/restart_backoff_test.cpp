#include "oreslang/runtime/TenantVmRestartBackoff.hpp"
#include <cstdlib>
#include <iostream>
using oreslang::runtime::vm::restart_backoff_deadline_ns;
constexpr auto MAX = std::numeric_limits<std::uint64_t>::max();
static std::uint64_t add_sat(std::uint64_t a, std::uint64_t b) {
    return b > MAX - a ? MAX : a + b;
}
static std::uint64_t oracle(std::uint64_t now, std::uint32_t base, std::size_t failures) {
    std::uint64_t delay = std::uint64_t{base} * 1000000;
    for (std::size_t i = 1; i < failures && i <= 16; ++i) delay = add_sat(delay, delay);
    return add_sat(now, delay);
}
static void check(std::uint64_t now, std::uint32_t base, std::size_t failures) {
    const auto actual = restart_backoff_deadline_ns(now, base, failures);
    if (actual != oracle(now, base, failures) || actual < now) std::abort();
}
int main() {
    const std::uint64_t times[] = {0, 1, MAX/2, MAX-1000000, MAX-1, MAX};
    const std::uint32_t bases[] = {0, 1, 10, 300000, UINT32_MAX};
    const std::size_t counts[] = {0, 1, 2, 16, 17, 18, SIZE_MAX};
    for (auto now : times) for (auto base : bases) for (auto n : counts) check(now, base, n);
    std::uint64_t rng = 0x4ef29ab1b7c3d681ULL;
    auto random = [&] { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
    for (unsigned i=0; i<100000; ++i) {
        auto now = random(); auto base = static_cast<std::uint32_t>(random());
        auto n = static_cast<std::size_t>(random()%40);
        check(now, base, n);
    }
    std::cout << "restart backoff: 100210 boundary and differential cases PASS\n";
}
