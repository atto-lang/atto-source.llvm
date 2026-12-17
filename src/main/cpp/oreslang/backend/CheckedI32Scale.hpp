#pragma once
// Pure checked-scale admission, shared by source analysis and lowering.
#include <cstdint>
#include <optional>
namespace oreslang {
struct CheckedI32Scale {
    unsigned shift;
    std::int64_t lo, hi;
    bool negative;
};
inline std::optional<CheckedI32Scale> checked_i32_scale(std::int64_t factor) {
    if(factor<-2147483648LL || factor>2147483647LL || factor==0 || factor==1) return std::nullopt;
    const bool negative=factor<0;
    const auto magnitude=negative?-factor:factor;
    if((magnitude & (magnitude-1))!=0) return std::nullopt;
    unsigned shift=0;
    for(auto f=magnitude;f>1;f/=2) ++shift;
    const auto negative_hi=2147483648LL/magnitude;
    return negative
        ? CheckedI32Scale{shift,-2147483647LL/magnitude,negative_hi>2147483647LL?2147483647LL:negative_hi,true}
        : CheckedI32Scale{shift,-2147483648LL/magnitude,2147483647LL/magnitude,false};
}
inline bool checked_i32_scale_interval(const CheckedI32Scale& scale,std::int64_t lo,std::int64_t hi) {
    return lo<=hi && lo>=scale.lo && hi<=scale.hi;
}
} // namespace oreslang
