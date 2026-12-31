#pragma once
#include <algorithm>
#include <cstdint>
#include <optional>
#include <stdexcept>

namespace oreslang::checked_i32_interval {
inline constexpr std::int64_t min=-2147483648LL, max=2147483647LL;
struct Interval {std::int64_t lo=min,hi=max;};
enum class Compare {Lt, Le, Gt, Ge, Eq, Ne};
inline bool possible(Compare op, Interval a, Interval b) {
    switch(op) {
        case Compare::Lt:return a.lo<b.hi;
        case Compare::Le:return a.lo<=b.hi;
        case Compare::Gt:return a.hi>b.lo;
        case Compare::Ge:return a.hi>=b.lo;
        case Compare::Eq:return a.lo<=b.hi&&b.lo<=a.hi;
        case Compare::Ne:return !(a.lo==a.hi&&b.lo==b.hi&&a.lo==b.lo);
    }
    throw std::runtime_error("invalid i32 predicate");
}
inline std::optional<Interval> restrict(Interval r, Compare op, std::int64_t k) {
    switch(op) {
        case Compare::Lt:r.hi=std::min(r.hi,k-1);break;
        case Compare::Le:r.hi=std::min(r.hi,k);break;
        case Compare::Gt:r.lo=std::max(r.lo,k+1);break;
        case Compare::Ge:r.lo=std::max(r.lo,k);break;
        case Compare::Eq:r.lo=std::max(r.lo,k);r.hi=std::min(r.hi,k);break;
        case Compare::Ne:if(r.lo==k)++r.lo;else if(r.hi==k)--r.hi;break;
        default:throw std::runtime_error("invalid i32 predicate");
    }
    if(r.lo>r.hi)return std::nullopt;
    return r;
}
}
