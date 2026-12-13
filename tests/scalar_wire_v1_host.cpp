// HOST_ONLY scalar interchange reference; not a native calling convention.
#include <array>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <vector>
using Bytes = std::array<std::uint8_t, 8>;
constexpr std::uint64_t EXP = UINT64_C(0x7ff0000000000000);
constexpr std::uint64_t FRAC = UINT64_C(0x000fffffffffffff);
constexpr std::uint64_t CANON = UINT64_C(0x7ff8000000000000);
static void check(bool ok) { if (!ok) throw std::runtime_error("wire invariant failed"); }
static std::uint64_t canonical(std::uint64_t b) {
    return (b & EXP) == EXP && (b & FRAC) != 0 ? CANON : b;
}
static Bytes encode(std::uint64_t b) {
    b = canonical(b);
    Bytes out{};
    for (unsigned i=0;i<8;++i) out[i] = static_cast<std::uint8_t>(b >> (8*i));
    return out;
}
static std::optional<std::uint64_t> decode(const std::uint8_t* p, std::size_t n) {
    if (n != 8 || p == nullptr) return std::nullopt;
    std::uint64_t b=0;
    for(unsigned i=0;i<8;++i) b |= std::uint64_t{p[i]} << (8*i);
    if (canonical(b) != b) return std::nullopt;
    return b;
}
static std::optional<bool> decode_bool(const std::uint8_t* p, std::size_t n) {
    if (n != 1 || p == nullptr || p[0] > 1) return std::nullopt;
    return p[0] == 1;
}
static Bytes oracle(std::uint64_t b) {
    constexpr std::uint64_t scale=UINT64_C(4503599627370496);
    if ((b/scale)%2048 == 2047 && b%scale != 0) b=CANON;
    Bytes out{};
    for(auto& byte:out){byte=static_cast<std::uint8_t>(b%256);b/=256;}
    return out;
}
static bool verify(std::uint64_t bits) {
    const auto b=encode(bits);
    check(b==oracle(bits));
    const auto value=decode(b.data(),b.size());
    check(value.has_value() && *value==canonical(bits) && encode(*value)==b);
    Bytes raw{};
    for(unsigned i=0;i<8;++i) raw[i]=static_cast<std::uint8_t>(bits>>(8*i));
    auto decoded=decode(raw.data(),raw.size());
    if(bits!=canonical(bits)){check(!decoded);return true;}
    check(decoded && *decoded==bits);return false;
}
int main(){
    unsigned rejected=0;
    for(unsigned i=0;i<256;++i){
        const auto byte=static_cast<std::uint8_t>(i);
        const auto value=decode_bool(&byte,1);
        if(i<=1)check(value && *value==(i==1));else{check(!value);++rejected;}
    }
    check(rejected==254);
    std::array<std::uint8_t,16> zeros{};
    for(unsigned n=0;n<=16;++n){if(n!=8)check(!decode(zeros.data(),n));if(n!=1)check(!decode_bool(zeros.data(),n));}
    check(!decode(nullptr,8) && !decode_bool(nullptr,1));
    check(encode(0)==Bytes{0,0,0,0,0,0,0,0});
    check(encode(UINT64_C(0x8000000000000000))==Bytes{0,0,0,0,0,0,0,128});
    check(encode(EXP)==Bytes{0,0,0,0,0,0,240,127});
    check(encode(EXP|UINT64_C(0x8000000000000000))==Bytes{0,0,0,0,0,0,240,255});
    check(encode(CANON)==Bytes{0,0,0,0,0,0,248,127});
    check(encode(UINT64_C(0x3ff0000000000000))==Bytes{0,0,0,0,0,0,240,63});
    const std::array<std::uint64_t,7> fractions{0,1,2,(UINT64_C(1)<<51)-1,UINT64_C(1)<<51,(UINT64_C(1)<<51)+1,FRAC};
    unsigned patterns=0, normalized=0;
    for(unsigned sign=0;sign<2;++sign)for(unsigned e=0;e<2048;++e)for(auto f:fractions){
        normalized+=verify((std::uint64_t{sign}<<63)|(std::uint64_t{e}<<52)|f)?1u:0u;
        ++patterns;
    }
    check(patterns==28672 && normalized==11);
    std::uint64_t x=UINT64_C(0x9e3779b97f4a7c15);
    unsigned random_normalized=0;
    for(unsigned i=0;i<100000;++i){x^=x<<13;x^=x>>7;x^=x<<17;random_normalized+=verify(x)?1u:0u;}
    std::cout<<"HOST_ONLY bool_bytes=256 bool_rejected="<<rejected<<" f64_patterns="<<patterns<<" normalized="<<normalized<<" generated_patterns=100000 generated_normalized="<<random_normalized<<" PASS\n";
}
