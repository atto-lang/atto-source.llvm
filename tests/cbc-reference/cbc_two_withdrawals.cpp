// Source-free reference; not an Atto compiler or guest.
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
using i64 = std::int64_t;
static i64 apply(i64 b, i64 a, i64 c) {
    if (b < 0 || a < 0 || c < 0 || a > b) return -1;
    const i64 r = b - a;
    return c > r ? -1 : r - c;
}
static void check(i64 actual, i64 expected) {
    if (actual != expected) std::abort();
}
int main() {
    i64 valid = 0, invalid = 0;
    for (int b = -128; b <= 127; ++b)
        for (int a = -128; a <= 127; ++a)
            for (int c = -128; c <= 127; ++c) {
                bool ok = b >= 0 && a >= 0 && c >= 0 && a+c <= b;
                check(apply(b,a,c), ok ? b-a-c : -1);
                if (ok) ++valid; else ++invalid;
            }
    const i64 m = std::numeric_limits<i64>::max();
    check(apply(m,m,0),0); check(apply(m,0,m),0);
    check(apply(m,m,1),-1); check(apply(m,m,m),-1);
    check(apply(m,std::numeric_limits<i64>::min(),0),-1); check(apply(100,40,30),30);
    check(apply(100,70,70),-1); check(apply(0,0,0),0);
    std::cout << "valid=" << valid << " invalid=" << invalid << " edges=8\n";
}
