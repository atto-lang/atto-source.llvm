#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>

/* Reference only: checked multiply then add, output unchanged on failure. */
static bool combine(int64_t a, int64_t b, int64_t *out) {
    int64_t p, v;
    if (__builtin_mul_overflow(a, INT64_C(3), &p)) return false;
    if (__builtin_add_overflow(p, b, &v)) return false;
    *out = v;
    return true;
}
static void check(int64_t a, int64_t b, uint64_t *ok, uint64_t *overflow) {
    __int128 p = (__int128)a * 3;
    __int128 s = p + b;
    bool expected = p >= INT64_MIN && p <= INT64_MAX && s >= INT64_MIN && s <= INT64_MAX;
    int64_t out = INT64_C(0x123456789abcdef);
    bool actual = combine(a,b,&out);
    if (actual != expected || (actual && out != s) || (!actual && out != INT64_C(0x123456789abcdef))) abort();
    if (actual) ++*ok; else ++*overflow;
}
int main(void) {
    const int64_t domain[] = {INT64_MIN, INT64_MIN/3-1, INT64_MIN/3,-42,-1,0,1,7,42,INT64_MAX/3,INT64_MAX/3+1,INT64_MAX};
    uint64_t ok=0, overflow=0;
    for (size_t i=0;i<sizeof domain/sizeof *domain;i++) for (size_t j=0;j<sizeof domain/sizeof *domain;j++) check(domain[i],domain[j],&ok,&overflow);
    if (ok!=82 || overflow!=62) abort();
    printf("SHARED_BOUNDARY_PASS valid=%llu overflow=%llu\n",(unsigned long long)ok,(unsigned long long)overflow);
    for (int64_t a=INT16_MIN;a<=INT16_MAX;a++) for (size_t j=0;j<sizeof domain/sizeof *domain;j++) check(a,domain[j],&ok,&overflow);
    int64_t value=0;
    if (!combine(11,9,&value) || value!=42) abort();
    printf("NATIVE_REFERENCE_PASS total=%llu valid=%llu overflow=%llu result=%lld\n",(unsigned long long)(ok+overflow),(unsigned long long)ok,(unsigned long long)overflow,(long long)value);
    return 0;
}
