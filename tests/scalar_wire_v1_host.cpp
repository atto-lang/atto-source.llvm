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
int main(int argc,char** argv){
    check(argc==3);
    std::ofstream records(argv[1],std::ios::binary),outcomes(argv[2],std::ios::binary);
    check(bool(records)&&bool(outcomes));
    for(unsigned i=0;i<256;++i){auto v=boolean(static_cast<unsigned char>(i));check(v.has_value()==(i<2));if(v)check(*v==(i==1));}
    unsigned count=0,changed=0;
    constexpr std::array<U,7> fractions{0,1,2,(U(1)<<51)-1,U(1)<<51,(U(1)<<51)+1,Frac};
    for(U sign=0;sign<2;++sign)for(U e=0;e<2048;++e)for(U f:fractions){
        const U x=(sign<<63)|(e<<52)|f, want=e==2047&&f!=0?Canon:x;
        const auto b=encode(x);check(decode(b)==want);check(encode(want)==b);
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
