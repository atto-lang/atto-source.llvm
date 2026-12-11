#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
extern int32_t atto_recover_i64(int64_t, int64_t, int64_t, int64_t, int64_t *, uint32_t *);
static const int64_t values[] = {INT64_MIN, INT64_MIN+1, -65536, -42, -2, -1, 0, 1, 2, 42, 65536, INT64_MAX-1, INT64_MAX};
static uint64_t digest = UINT64_C(14695981039346656037);
static void hash(uint64_t n) {
    for (unsigned i=0; i<8; ++i) { digest ^= n & 255; digest *= UINT64_C(1099511628211); n >>= 8; }
}
int main(void) {
    const int64_t choices[] = {INT64_MIN, 73, INT64_MAX};
    unsigned counts[4] = {0};
    for (unsigned i=0;i<13;++i) for (unsigned j=0;j<13;++j) for (unsigned k=0;k<13;++k)
    for (unsigned f=0;f<3;++f) for (unsigned p=0;p<3;++p) {
        int64_t x=values[i], y=values[j], d=values[k], fallback=choices[f], prior=choices[p];
        int64_t out=prior, expected=prior; uint32_t trace=0, route=0; int32_t status=0;
        __int128 magnitude=x<0?-(__int128)x:x;
        if(magnitude>INT64_MAX) { expected=fallback; route=9; counts[1]++; }
        else if(d==0) { status=2; route=3; counts[3]++; }
        else {
            __int128 quotient=(__int128)y/d;
            if(quotient>INT64_MAX || quotient<INT64_MIN) { expected=fallback; route=11; counts[2]++; }
            else { expected=(int64_t)(magnitude>quotient?magnitude:quotient); route=7; counts[0]++; }
        }
        int32_t actual=atto_recover_i64(x,y,d,fallback,&out,&trace);
        assert(actual==status && out==expected && trace==route);
        hash((uint64_t)x); hash((uint64_t)y); hash((uint64_t)d); hash((uint64_t)fallback); hash((uint64_t)prior);
        hash((uint64_t)actual); hash((uint64_t)out); hash(trace);
    }
    printf("normal=%u abs_catch=%u div_catch=%u propagated=%u digest=%016" PRIx64 "\n",counts[0],counts[1],counts[2],counts[3],digest);
}
