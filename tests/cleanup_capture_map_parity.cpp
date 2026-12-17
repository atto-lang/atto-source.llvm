#include "CleanupCaptureMap.hpp"
#include <climits>
#include <cstdio>
#include <cstdlib>
using oreslang::runtime::CleanupCaptureMap;
static unsigned long long comparisons;
static void verify(int capacity, std::uint64_t mask) {
    int n = 0;
    bool hole = false, valid = capacity >= 0 && capacity <= 64;
    for (int bit = 0; bit < 64; ++bit) {
        if ((mask >> bit) & 1) {
            if (hole || bit >= capacity) valid = false;
            ++n;
        } else hole = true;
    }
    if (CleanupCaptureMap::valid(capacity, mask) != valid ||
        CleanupCaptureMap::next_init(capacity, mask) != (valid && n < capacity ? n : -1) ||
        CleanupCaptureMap::next_drop(capacity, mask) != (valid ? n - 1 : -1) ||
        CleanupCaptureMap::complete(capacity, mask) != (valid && n == capacity)) std::abort();
    ++comparisons;
}
int main() {
    for (int cap = 0; cap <= 16; ++cap)
        for (unsigned mask = 0; mask < 65536; ++mask) verify(cap, mask);
    for (int cap = 0; cap <= 64; ++cap) {
        std::uint64_t mask = 0;
        for (int k = 0; k <= cap; ++k) {
            std::uint64_t prefix = 0;
            if (!CleanupCaptureMap::try_prefix(k, prefix) || prefix != mask) std::abort();
            verify(cap, mask);
            for (int bit = 0; bit < 64; ++bit) verify(cap, mask ^ (std::uint64_t{1} << bit));
            if (k < cap) mask |= std::uint64_t{1} << k;
        }
    }
    const int bad[] = {-1, 65, INT_MIN, INT_MAX};
    for (int cap : bad) {
        verify(cap, 0); verify(cap, UINT64_MAX);
        std::uint64_t unchanged = 42;
        if (CleanupCaptureMap::try_prefix(cap, unchanged) || unchanged != 42) std::abort();
    }
    std::printf("CLEANUP_CAPTURE_MAP_PARITY comparisons=%llu\n", comparisons);
}
