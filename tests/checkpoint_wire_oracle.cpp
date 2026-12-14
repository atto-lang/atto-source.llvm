// Independent host-only checkpoint envelope oracle, not runtime qualification.
#include <openssl/evp.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>
using Bytes = std::vector<std::uint8_t>;
constexpr std::size_t Header = 168, Trailer = 32, Max = 1048576;
static void require(bool b, const char* msg) { if (!b) throw std::logic_error(msg); }
static void reject(bool b) { if (!b) throw std::invalid_argument("invalid envelope"); }
static Bytes digest(const Bytes& b) {
    Bytes out(32); unsigned n = 0;
    require(EVP_Digest(b.data(), b.size(), out.data(), &n, EVP_sha256(), nullptr) == 1 && n == 32, "SHA256 failed");
    return out;
}
static void put(Bytes& b, std::uint64_t n, unsigned width) {
    for (unsigned i = width; i > 0; --i) b.push_back(static_cast<std::uint8_t>(n >> ((i - 1) * 8)));
}
static std::uint64_t get(const Bytes& b, std::size_t p, unsigned width) {
    reject(p <= b.size() && width <= b.size() - p);
    std::uint64_t n = 0; for (unsigned i = 0; i < width; ++i) n = (n << 8) | b[p + i]; return n;
}
struct Identity {
    std::array<std::uint8_t,16> actor{0x12,0x34,0x56,0x78,0x12,0x34,0x43,0x21,0x81,0x23,0,0,0,0,0,1};
    std::uint64_t epoch = 42;
    std::array<std::uint8_t,128> hashes{};
    Identity() { for (unsigned i=0; i<128; ++i) hashes[i]=static_cast<std::uint8_t>(0xaa+0x11*(i/32)); }
};
static Bytes encode(const Identity& id, const Bytes& state) {
    reject(id.epoch != 0 && id.epoch <= INT64_MAX && state.size() <= Max);
    Bytes b{'O','R','E','S','C','P','0','1'}; put(b,1,4);
    b.insert(b.end(),id.actor.begin(),id.actor.end()); put(b,id.epoch,8);
    b.insert(b.end(),id.hashes.begin(),id.hashes.end()); put(b,state.size(),4);
    require(b.size()==Header,"header size"); b.insert(b.end(),state.begin(),state.end());
    const auto hash=digest(b); b.insert(b.end(),hash.begin(),hash.end()); return b;
}
static Bytes decode(const Identity& id, const Bytes& b) {
    reject(id.epoch != 0 && id.epoch <= INT64_MAX && b.size()>=Header+Trailer && b.size()<=Header+Trailer+Max);
    reject(std::equal(b.begin(),b.begin()+8,"ORESCP01") && get(b,8,4)==1);
    reject(std::equal(id.actor.begin(),id.actor.end(),b.begin()+12) && get(b,28,8)==id.epoch);
    reject(std::equal(id.hashes.begin(),id.hashes.end(),b.begin()+36));
    const auto size=get(b,164,4); reject(size<=Max && Header+size+Trailer==b.size());
    const auto hash=digest(Bytes(b.begin(),b.end()-Trailer));
    reject(std::equal(hash.begin(),hash.end(),b.end()-Trailer));
    return Bytes(b.begin()+Header,b.end()-Trailer);
}
template<class F> static void negative(F f) { try { f(); } catch(const std::invalid_argument&) { return; } throw std::logic_error("negative accepted"); }
static std::string hex(const Bytes& b) { std::string s; for(auto x:b) { s+="0123456789abcdef"[x>>4]; s+="0123456789abcdef"[x&15]; } return s; }
int main() {
    Identity id; unsigned checks=0; std::mt19937 r(0xC0DEC0DE);
    for(unsigned i=0;i<1024;++i) { Bytes state(r()%500); for(auto& x:state)x=static_cast<std::uint8_t>(r()); require(decode(id,encode(id,state))==state,"round trip"); ++checks; }
    const auto golden=encode(id,{10,255});
    require(golden.size()==202 && hex(digest(golden))=="c054268972740370c1be5ff20ceeda21edd17282a69692203acca15b4e6c1793","golden mismatch"); ++checks;
    require(decode(id,golden)==Bytes({10,255}),"golden state"); ++checks;
    for(std::size_t i=0;i<golden.size();++i) { auto b=golden; b[i]^=1; negative([&]{decode(id,b);}); ++checks; }
    for(std::size_t i=0;i<golden.size();++i) { Bytes b(golden.begin(),golden.begin()+i); negative([&]{decode(id,b);}); ++checks; }
    auto trailing=golden; trailing.push_back(0); negative([&]{decode(id,trailing);}); ++checks;
    auto oversized=golden; std::fill(oversized.begin()+164,oversized.begin()+168,255); negative([&]{decode(id,oversized);}); ++checks;
    for(unsigned i=0;i<6;++i) { auto other=id; if(i==0)other.actor[0]^=1; else if(i==1)++other.epoch; else other.hashes[(i-2)*32]^=1; negative([&]{decode(other,golden);}); ++checks; }
    for(auto epoch:{std::uint64_t(0),std::uint64_t(1)<<63}) { auto other=id; other.epoch=epoch; negative([&]{encode(other,{});}); ++checks; }
    Bytes large(Max,0x5a); require(decode(id,encode(id,large))==large,"max state"); ++checks;
    negative([&]{encode(id,Bytes(Max+1));}); ++checks;
    std::cout<<"HOST_MODEL checkpoint envelope PASS checks="<<checks<<'\n';
}
