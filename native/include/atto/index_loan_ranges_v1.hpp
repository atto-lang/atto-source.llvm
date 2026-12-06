#pragma once
#include <cstdint>
#include <optional>
#include <utility>
namespace atto::compiler {
// Geometry only. The caller must independently establish live allocation
// identity, typed layout and complete evaluated-index coverage.
class IndexLoanLayoutV1 {
    static constexpr std::uint64_t cap = UINT64_C(1) << 32;
    std::uint64_t base_, count_, stride_, offset_, width_;
    IndexLoanLayoutV1(std::uint64_t b,std::uint64_t n,std::uint64_t s,std::uint64_t o,std::uint64_t w)
        : base_(b),count_(n),stride_(s),offset_(o),width_(w) {}
    bool valid_range(std::uint64_t lo,std::uint64_t hi) const { return lo<hi && hi<=count_; }
public:
    static std::optional<IndexLoanLayoutV1> create(std::uint64_t b,std::uint64_t n,std::uint64_t s,
        std::uint64_t o,std::uint64_t w) {
        if (!n || !s || !w || o>s || w>s-o || b>cap || n>(cap-b)/s) return std::nullopt;
        return IndexLoanLayoutV1(b,n,s,o,w);
    }
    std::optional<std::pair<std::uint64_t,std::uint64_t>> field_bytes(std::uint64_t i) const {
        if(i>=count_) return std::nullopt;
        const auto lo=base_+i*stride_+offset_;
        return std::pair<std::uint64_t,std::uint64_t>{lo,lo+width_};
    }
    std::optional<bool> ranges_disjoint(std::uint64_t lo,std::uint64_t hi,std::uint64_t l,std::uint64_t h) const {
        if(!valid_range(lo,hi)||!valid_range(l,h))return std::nullopt;
        return hi<=l||h<=lo;
    }
    // Same proven allocation, origin, stride, nominal layout and lifetime only.
    std::optional<bool> field_ranges_disjoint(std::uint64_t lo,std::uint64_t hi,
        std::uint64_t other_offset,std::uint64_t other_width,std::uint64_t l,std::uint64_t h) const {
        if(!valid_range(lo,hi)||!valid_range(l,h)||!other_width||
            other_offset>stride_||other_width>stride_-other_offset)return std::nullopt;
        return hi<=l||h<=lo||offset_+width_<=other_offset||other_offset+other_width<=offset_;
    }
};
}
