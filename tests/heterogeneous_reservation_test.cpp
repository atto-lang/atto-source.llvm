#include "oreslang/runtime/DopHeterogeneousLayout.hpp"
#include <algorithm>
#include <iostream>
using namespace oreslang::dop;
using Groups = std::vector<std::vector<std::uint32_t>>;
static void require(bool ok) { if (!ok) throw std::runtime_error("reservation mismatch"); }
static void check(std::uint64_t rows, const std::vector<FieldSpec>& fields,
                  HeterogeneousLayout kind, std::uint32_t lanes, const Groups& groups) {
    HeterogeneousPlan p(kind, rows, fields, lanes, groups);
    std::uint32_t alignment = 1;
    std::uint64_t extent = 0;
    for (const auto& s : p.segments()) {
        alignment = std::max(alignment, s.alignment);
        while (extent % s.alignment) ++extent;
        require(s.base == extent);
        extent += s.bytes;
    }
    auto reserved = extent;
    while (reserved % alignment) ++reserved;
    require(p.physical_bytes() == extent && p.allocation_alignment() == alignment && p.aligned_reservation_bytes() == reserved);
    require(HeterogeneousPlan(kind, rows, fields, lanes, groups, extent, extent).physical_bytes() == extent);
    if (extent) {
        bool rejected = false;
        try { (void)HeterogeneousPlan(kind, rows, fields, lanes, groups, extent, extent - 1); }
        catch (const std::length_error&) { rejected = true; }
        require(rejected);
    }
}
int main() {
    std::size_t cases = 0;
    using K = HeterogeneousLayout;
    for (std::uint32_t a=1; a<=4096; a*=2) for (std::uint32_t b=1; b<=4096; b*=2)
        for (std::uint64_t rows : {0,1,2,3,5,7,8,9,17,33}) {
            const std::vector<FieldSpec> fields{{a,a},{b,b},{1,1}};
            check(rows,fields,K::AoS,1,{}); ++cases;
            check(rows,fields,K::SoA,1,{}); ++cases;
            for (std::uint32_t lanes=1;lanes<=1024;lanes*=2) { check(rows,fields,K::AoSoA,lanes,{}); ++cases; }
            check(rows,fields,K::SoAoS,1,{{2,0},{1}}); ++cases;
            check(rows,fields,K::SoAoS,1,{{1},{0},{2}}); ++cases;
        }
    const auto max = std::numeric_limits<std::uint64_t>::max();
    HeterogeneousPlan limit(K::SoA,max/17,{{8,8},{4,4},{4,4},{1,1}});
    require(limit.physical_bytes()==max && limit.allocation_alignment()==8);
    bool overflow=false;
    try { (void)limit.aligned_reservation_bytes(); } catch (const std::overflow_error&) { overflow=true; }
    require(overflow);
    for (const Groups& bad : {Groups{{0,1}}, Groups{{0},{0}}}) {
        bool rejected=false;
        try { (void)HeterogeneousPlan(K::SoAoS,1,{{1,1}},1,bad); } catch (const std::invalid_argument&) { rejected=true; }
        require(rejected);
    }
    require(cases==25350);
    std::cout << "LLVM_RESERVATION_PASS cases=" << cases << '\n';
}
