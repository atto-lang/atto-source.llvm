// Standalone reference only: no Atto compiler or guest is invoked.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
extern "C" int checked(int, std::int64_t, std::int64_t, std::int64_t*);
using I = std::int64_t;
using U = std::uint64_t;
using W = __int128;
constexpr I lo = std::numeric_limits<I>::min(), hi = std::numeric_limits<I>::max();
constexpr I sentinel = 0x123456789abcdef;
constexpr std::array<I,13> edges{lo,lo+1,-3037000500LL,-3037000499LL,-2,-1,0,1,2,3037000499LL,3037000500LL,hi-1,hi};
U seed = 20261210;
I next() {
    seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
    I result; std::memcpy(&result,&seed,sizeof result); return result;
}
std::array<unsigned,3> counts{};
bool test(I a,I b) {
    for(int op=0;op<6;++op) {
        W x=a,y=b,v=0;
        int status=0;
        if((op==4 || op==5) && b==0) status=2;
        else {
            switch(op) {case 0:v=x+y;break;case 1:v=x-y;break;case 2:v=x*y;break;
                case 3:v=-x;break;case 4:v=x/y;break;case 5:v=x%y;break;}
            if(v<lo || v>hi) status=1;
        }
        I expected=status==0?static_cast<I>(v):sentinel,out=sentinel;
        int observed=checked(op,a,b,&out);
        if(observed!=status || out!=expected) {
            std::fprintf(stderr,"ORACLE_MISMATCH op=%d a=%lld b=%lld status=%d observed=%d expected=%lld out=%lld\n",op,(long long)a,(long long)b,status,observed,(long long)expected,(long long)out);return false;
        }
        ++counts[status];
    }
    return true;
}
int main() {
    for(I a:edges) for(I b:edges) if(!test(a,b)) return 1;
    for(int i=0;i<4096;++i) {I a=next(),b=next(); if(!test(a,b)) return 1;}
    for(I b:edges) for(int i=0;i<64;++i) if(!test(next(),b)) return 1;
    I out=42;
    if(checked(6,0,0,&out)!=3 || out!=42) {std::fputs("ORACLE_MISMATCH invalid dispatch\n",stderr);return 1;}
    unsigned total=counts[0]+counts[1]+counts[2];
    if(total!=30582 || !counts[0] || !counts[1] || !counts[2]) return 2;
    std::printf("ORACLE_PASS comparisons=%u value=%u overflow=%u zero=%u invalid=1\n",total,counts[0],counts[1],counts[2]);
}
