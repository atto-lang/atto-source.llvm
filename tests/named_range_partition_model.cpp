// Independent model of named-range admission and final-arm elision.
// This tests the mathematical contract, not the Rust parser or emitted LLVM IR.
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <vector>
using I = __int128_t;
struct Span { I lo, hi; };
using Arms = std::vector<Span>;
static uint64_t cases = 0, observations = 0, admitted = 0;
static bool contains(Span s, I x) { return s.lo <= x && x <= s.hi; }
static bool frontier(Arms a, I min, I max, bool wildcard) {
    if (a.empty()) return wildcard;
    for (auto s : a) if (s.lo < min || s.hi > max || s.lo > s.hi) return false;
    std::sort(a.begin(), a.end(), [](Span x, Span y) { return x.lo < y.lo || (x.lo == y.lo && x.hi < y.hi); });
    I next = min;
    bool gap = false;
    for (auto s : a) {
        if (s.lo < next) return false;
        if (s.lo > next) gap = true;
        next = s.hi + 1;
    }
    gap = gap || next <= max;
    return gap == wildcard;
}
// Membership is constant on each cell cut by lo and hi+1. One representative
// per cell suffices even for a full 2^64-element domain.
static std::vector<I> representatives(const Arms& a, I min, I max) {
    std::vector<I> p{min};
    for (auto s : a) {
        if (min <= s.lo && s.lo <= max) p.push_back(s.lo);
        if (min <= s.hi && s.hi < max) p.push_back(s.hi + 1);
    }
    std::sort(p.begin(), p.end());
    p.erase(std::unique(p.begin(), p.end()), p.end());
    return p;
}
static void require(bool ok) { if (!ok) throw std::runtime_error("named-range model counterexample"); }
static void check(const Arms& a, I min, I max, bool wildcard) {
    ++cases;
    bool oracle = true, gap = false;
    for (auto s : a) if (s.lo < min || s.hi > max || s.lo > s.hi) oracle = false;
    auto points = representatives(a, min, max);
    for (I x : points) {
        size_t n = 0;
        for (auto s : a) n += contains(s, x);
        if (n > 1) oracle = false;
        if (n == 0) gap = true;
    }
    oracle = oracle && (gap == wildcard);
    const bool accepted = frontier(a, min, max, wildcard);
    require(accepted == oracle);
    if (!accepted) return;
    ++admitted;
    for (I x : points) {
        size_t expected = 0;
        while (expected < a.size() && !contains(a[expected], x)) ++expected;
        const size_t count = a.size() + size_t(wildcard);
        require(count > 0 && expected < count);
        size_t lowered = 0;
        while (lowered + 1 < count && !contains(a[lowered], x)) ++lowered;
        require(lowered == expected);
        ++observations;
    }
}
static void enumerate(Arms& a, const Arms& choices, I min, I max, size_t depth) {
    check(a, min, max, false);
    check(a, min, max, true);
    if (depth == 0) return;
    for (auto s : choices) { a.push_back(s); enumerate(a, choices, min, max, depth - 1); a.pop_back(); }
}
int main() {
    Arms a, small;
    for (I lo = -2; lo <= 2; ++lo) for (I hi = lo; hi <= 2; ++hi) small.push_back({lo, hi});
    small.push_back({1, -1}); small.push_back({-3, -2}); small.push_back({2, 3});
    enumerate(a, small, -2, 2, 4);
    const I min = std::numeric_limits<int64_t>::min(), max = std::numeric_limits<int64_t>::max();
    Arms full{{min,max},{min,min},{max,max},{min,-1},{0,max},{min,0},{1,max},{0,0},{-1,1},{min+1,max-1},{min,min-1},{max+1,max},{max,min}};
    enumerate(a, full, min, max, 4);
    // Explicit witnesses detect three common weakened policies.
    require(!frontier({{min,0},{0,max}},min,max,false)); // endpoint overlap
    require(!frontier({{min,-1},{1,max}},min,max,false)); // missing zero
    require(!frontier({{min,max}},min,max,true)); // dead wildcard
    std::cout << "NAMED_RANGE_MODEL_PASS cases=" << cases << " admitted=" << admitted << " observations=" << observations << "\n";
}
