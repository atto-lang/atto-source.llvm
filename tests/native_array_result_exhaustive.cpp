#include "NativeArrayResultContract.hpp"
#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <limits>
using namespace oreslang::native::adt;

static bool same(const AppendResult& a, const AppendResult& b) {
    return a.variant == b.variant && a.error == b.error;
}
static bool valid(unsigned v, unsigned e) {
    return (v == 0 && e == 0) || (v == 1 && (e == 1 || e == 2));
}
static MatchProof reference(const MatchArm* arms, std::size_t count) {
    if (!arms || count < 1 || count > 4) return MatchProof::BadArity;
    std::array<bool, 3> seen{};
    for (std::size_t i = 0; i < count; ++i) {
        if (arms[i].guarded) return MatchProof::GuardNeedsProof;
        unsigned p = static_cast<unsigned>(arms[i].pattern);
        if (p > 4 || (p == 4 && i + 1 != count)) return MatchProof::InvalidPattern;
        bool any = false, overlap = false;
        for (unsigned v = 0; v < 3; ++v) {
            bool selects = p == v || (p == 3 && v != 0) || (p == 4 && !seen[v]);
            if (selects) { any = true; overlap |= seen[v]; seen[v] = true; }
        }
        if (!any) return MatchProof::DeadArm;
        if (overlap) return MatchProof::Overlapping;
    }
    return seen[0] && seen[1] && seen[2] ? MatchProof::Exhaustive : MatchProof::NonExhaustive;
}
int main() {
    const AppendResult sentinel{ResultVariant::Err, ArrayError::NoMemory};
    std::uint64_t decoded=0, encoded=0, patterns=0, statuses=0;
    unsigned accepted=0;
    for (unsigned a=0; a<256; ++a) for (unsigned b=0; b<256; ++b) for (unsigned c=0; c<256; ++c) {
        std::uint8_t bytes[]{static_cast<std::uint8_t>(a), static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(c)};
        AppendResult out=sentinel;
        bool ok=decode_append_result(bytes,3,out);
        assert(ok == (a==1 && valid(b,c)));
        if (ok) {
            ++accepted;
            std::uint8_t round[]{0,0,0};
            assert(encode_append_result(out,round));
            assert(round[0]==a && round[1]==b && round[2]==c);
        } else assert(same(out,sentinel));
        ++decoded;
    }
    assert(accepted==3);
    for (unsigned v=0; v<256; ++v) for (unsigned e=0; e<256; ++e) {
        AppendResult in{static_cast<ResultVariant>(v),static_cast<ArrayError>(e)};
        std::uint8_t bytes[]{99,98,97};
        bool ok=encode_append_result(in,bytes);
        assert(ok==valid(v,e));
        if (ok) {
            AppendResult out=sentinel;
            assert(decode_append_result(bytes,3,out) && same(in,out));
        } else assert(bytes[0]==99 && bytes[1]==98 && bytes[2]==97);
        ++encoded;
    }
    for (unsigned high=0; high<65536; ++high) for (unsigned low: {0u,1u,2u,3u,255u,65535u}) {
        std::uint32_t status=(high<<16)|low;
        AppendResult out=sentinel;
        bool ok=decode_checked_append(status,out);
        assert(ok==(status<=2));
        if (ok) assert(static_cast<unsigned>(out.variant)==(status!=0) && static_cast<unsigned>(out.error)==status);
        else assert(same(out,sentinel));
        ++statuses;
    }
    std::array<MatchArm,4> arms{};
    unsigned total=1;
    for (unsigned n=1;n<=4;++n) {
        total*=12;
        for (unsigned code=0;code<total;++code) {
            unsigned x=code;
            for (unsigned i=0;i<n;++i) { arms[i]={static_cast<Pattern>((x%12)/2),bool(x%2)}; x/=12; }
            assert(prove_array_append_match(arms.data(),n)==reference(arms.data(),n));
            ++patterns;
        }
    }
    assert(prove_array_append_match(nullptr,1)==MatchProof::BadArity);
    assert(prove_array_append_match(arms.data(),0)==MatchProof::BadArity);
    assert(prove_array_append_match(arms.data(),5)==MatchProof::BadArity);
    std::uint8_t ok[]{1,0,0};
    for (std::size_t n: {0u,1u,2u,4u,5u}) { AppendResult out=sentinel; assert(!decode_append_result(ok,n,out) && same(out,sentinel)); }
    AppendResult out=sentinel; assert(!decode_append_result(nullptr,3,out) && same(out,sentinel));
    std::cout << "ARRAY_RESULT_EXHAUSTIVE wire="<<decoded<<" canonical="<<accepted<<" encode="<<encoded<<" status="<<statuses<<" patterns="<<patterns<<"\n";
}
