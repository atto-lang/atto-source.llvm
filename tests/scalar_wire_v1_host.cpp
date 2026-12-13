// HOST_ONLY scalar interchange candidate. Not native FFI or compiler integration.
#include <array>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
using U = std::uint64_t;
using Bytes = std::array<unsigned char,8>;
constexpr U Exp=0x7ff0000000000000ULL,Frac=0x000fffffffffffffULL,Canon=0x7ff8000000000000ULL;
void check(bool ok){if(!ok)throw std::runtime_error("scalar wire invariant");}
Bytes encode(U x){
    if((x&Exp)==Exp && (x&Frac)!=0)x=Canon;
    Bytes b{};for(unsigned i=0;i<8;++i)b[i]=static_cast<unsigned char>(x>>(8*i));return b;
}
std::optional<U> decode(const Bytes& b){
    U x=0;for(unsigned i=0;i<8;++i)x|=U(b[i])<<(8*i);
    if(encode(x)!=b)return {};
    return x;
}
std::optional<bool> boolean(unsigned char x){if(x>1)return {};return x==1;}
// Independent arithmetic oracle from the overlapping native wire reference.
Bytes arithmetic_oracle(U x){
    constexpr U scale=4503599627370496ULL;
    if((x/scale)%2048==2047 && x%scale!=0)x=Canon;
    Bytes b{};for(auto& byte:b){byte=static_cast<unsigned char>(x%256);x/=256;}return b;
}
std::optional<U> decode_span(const unsigned char* p,std::size_t n){
    if(p==nullptr || n!=8)return {};
    Bytes b{};for(std::size_t i=0;i<n;++i)b[i]=p[i];return decode(b);
}
std::optional<bool> boolean_span(const unsigned char* p,std::size_t n){
    if(p==nullptr || n!=1)return {};
    return boolean(*p);
}
void extra_controls(){
    std::array<unsigned char,16> zeros{};
    for(std::size_t n=0;n<=16;++n){
        if(n!=8)check(!decode_span(zeros.data(),n));
        if(n!=1)check(!boolean_span(zeros.data(),n));
    }
    check(!decode_span(nullptr,8) && !boolean_span(nullptr,1));
    check(encode(0)==Bytes{0,0,0,0,0,0,0,0});
    check(encode(Exp)==Bytes{0,0,0,0,0,0,240,127});
    check(encode(Exp|(U(1)<<63))==Bytes{0,0,0,0,0,0,240,255});
    check(encode(0x3ff0000000000000ULL)==Bytes{0,0,0,0,0,0,240,63});
    U x=0x9e3779b97f4a7c15ULL;unsigned rejected=0;
    for(unsigned i=0;i<100000;++i){
        x^=x<<13;x^=x>>7;x^=x<<17;
        auto b=encode(x);check(b==arithmetic_oracle(x));
        const auto canonical=decode_span(b.data(),b.size());
        check(canonical.has_value() && canonical==decode(b) && encode(*canonical)==b);
        Bytes raw{};U r=x;for(auto& byte:raw){byte=static_cast<unsigned char>(r%256);r/=256;}
        const auto v=decode_span(raw.data(),raw.size());
        check(v.has_value()==(raw==b));if(v)check(*v==x);else ++rejected;
    }
    check(rejected==58);
    std::cout<<"SCALAR_WIRE_EXTRA_PASS generated=100000 noncanonical=58 length_and_null_controls=yes\n";
}
int main(int argc,char** argv){
    extra_controls();
    check(argc==3);
    std::ofstream records(argv[1],std::ios::binary),outcomes(argv[2],std::ios::binary);
    check(bool(records)&&bool(outcomes));
    for(unsigned i=0;i<256;++i){auto byte=static_cast<unsigned char>(i);auto v=boolean(byte);check(boolean_span(&byte,1)==v);check(v.has_value()==(i<2));if(v)check(*v==(i==1));}
    unsigned count=0,changed=0;
    constexpr std::array<U,7> fractions{0,1,2,(U(1)<<51)-1,U(1)<<51,(U(1)<<51)+1,Frac};
    for(U sign=0;sign<2;++sign)for(U e=0;e<2048;++e)for(U f:fractions){
        const U x=(sign<<63)|(e<<52)|f, want=e==2047&&f!=0?Canon:x;
        const auto b=encode(x);check(b==arithmetic_oracle(x));check(decode(b)==want);check(decode_span(b.data(),b.size())==want);check(encode(want)==b);
        Bytes raw{};for(unsigned i=0;i<8;++i)raw[i]=static_cast<unsigned char>(x>>(8*i));
        const auto v=decode(raw);check(v.has_value()==(x==want));if(v)check(*v==x);else ++changed;
        records.write(reinterpret_cast<const char*>(b.data()),8);outcomes.put(static_cast<char>(v.has_value()));++count;
    }
    check(count==28672&&changed==11);
    check(encode(U(1)<<63)==Bytes{0,0,0,0,0,0,0,128});
    check(encode(Canon)==Bytes{0,0,0,0,0,0,248,127});
    records.close();outcomes.close();check(bool(records)&&bool(outcomes));
    std::cout<<"SCALAR_WIRE_REFERENCE_PASS bool=256 f64=28672 noncanonical=11\n";
}
