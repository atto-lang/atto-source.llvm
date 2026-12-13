/* Native/Wasm reference for checked i32 scale. Not Atto compiler lowering. */
#include <stdint.h>
#define BAD INT64_MIN

int64_t scale_mul(int32_t x, uint32_t k) {
    if (k > 30) return BAD;
    int64_t value = (int64_t)x * (INT64_C(1) << k);
    return value < INT32_MIN || value > INT32_MAX ? BAD : value;
}

int64_t scale_shift(int32_t x, uint32_t k) {
    if (k > 30) return BAD;
    int64_t factor = INT64_C(1) << k;
    if (x < INT32_MIN / factor || x > INT32_MAX / factor) return BAD;
    /* Shift unsigned bits, then decode mathematically; no signed-shift UB
       or implementation-defined out-of-range unsigned-to-signed conversion. */
    uint32_t bits = (uint32_t)x << k;
    return bits <= INT32_MAX ? (int64_t)bits : (int64_t)bits - INT64_C(4294967296);
}

#ifdef NATIVE_REPLAY
#include <stdio.h>
#include <stdlib.h>
static uint64_t cases, admitted, denied;
static void check(int32_t x, uint32_t k) {
    int64_t a=scale_mul(x,k), b=scale_shift(x,k);
    if(a!=b) abort();
    ++cases; if(a==BAD) ++denied; else ++admitted;
}
int main(void) {
    for(uint32_t k=0;k<=30;k++) {
        int64_t f=INT64_C(1)<<k, lo=INT32_MIN/f, hi=INT32_MAX/f;
        for(int32_t x=-32768;x<=32767;x++) check(x,k);
        int64_t edges[]={INT32_MIN,INT32_MAX,lo-1,lo,lo+1,hi-1,hi,hi+1,-1,0,1};
        for(unsigned i=0;i<sizeof(edges)/sizeof(edges[0]);i++)
            if(edges[i]>=INT32_MIN && edges[i]<=INT32_MAX) check((int32_t)edges[i],k);
        uint32_t state=0x4154544fu;
        for(unsigned i=0;i<4096;i++) {
            state=state*UINT32_C(1664525)+UINT32_C(1013904223);
            int64_t signed_value=state<=INT32_MAX?(int64_t)state:(int64_t)state-INT64_C(4294967296);
            check((int32_t)signed_value,k);
        }
    }
    for(uint32_t k=31;k<64;k++) { check(INT32_MIN,k); check(0,k); check(INT32_MAX,k); }
    check(0,UINT32_MAX);
    printf("I32_SCALE_NATIVE_REFERENCE_PASS cases=%llu admitted=%llu denied=%llu\n",(unsigned long long)cases,(unsigned long long)admitted,(unsigned long long)denied);
    return 0;
}
#endif
