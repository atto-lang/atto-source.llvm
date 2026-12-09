#pragma once
// Pure checked-scale admission, shared by source analysis and lowering.
#include <cstdint>
#include <optional>
namespace oreslang {
struct CheckedI32Scale {
    unsigned shift;
    std::int64_t lo, hi;
};
inline std::optional<CheckedI32Scale> checked_i32_scale(std::int64_t factor) {
    if(factor<2 || factor>2147483647LL || (factor & (factor-1))!=0) return std::nullopt;
    unsigned shift=0;
    for(auto f=factor;f>1;f/=2) ++shift;
    return CheckedI32Scale{shift,-2147483648LL/factor,2147483647LL/factor};
}
inline bool checked_i32_scale_interval(const CheckedI32Scale& scale,std::int64_t lo,std::int64_t hi) {
    return lo<=hi && lo>=scale.lo && hi<=scale.hi;
}
} // namespace oreslang
