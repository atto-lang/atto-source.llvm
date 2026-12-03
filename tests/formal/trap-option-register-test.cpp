#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
struct ScalarResult { std::uint64_t kind; std::uint64_t payload; };
static_assert(sizeof(ScalarResult) == 16);
extern "C" ScalarResult atto_trap_option_register(std::uint32_t, std::uint64_t);
static std::uint64_t cases = 0;
void check(std::uint32_t tag, std::uint64_t payload) {
    const ScalarResult result = atto_trap_option_register(tag, payload);
    const auto expected_kind = tag == 1 ? 0u : tag == 0 ? 1u : 2u;
    if (result.kind != expected_kind || result.payload != (tag == 1 ? payload : 0)) {
        std::cerr << "mismatch at case " << cases << '\n';
        std::abort();
    }
    ++cases;
}
int main() {
    constexpr std::array<std::uint64_t, 8> edges{0,1,42,UINT64_MAX,1ULL<<63,(1ULL<<63)-1,0xffffffffULL,0x100000000ULL};
    for (std::uint32_t tag = 0; tag < 65536; ++tag)
        for (auto payload : edges) check(tag,payload);
    for (auto tag : {0x10000u,0x7fffffffu,0x80000000u,0xfffffffeu,0xffffffffu})
        for (auto payload : edges) check(tag,payload);
    for (std::uint64_t payload = 0; payload < 65536; ++payload)
        for (auto tag : {0u,1u,2u,0xffffffffu}) check(tag,payload);
    std::uint64_t seed=0x7265676973746572ULL;
    for (std::uint32_t i=0;i<65536;++i) {
        seed ^= seed<<13; seed ^= seed>>7; seed ^= seed<<17;
        check(static_cast<std::uint32_t>(seed),seed);
        check(1,seed);
    }
    std::cout << "native register-kernel cases=" << cases << " failures=0\n";
}
