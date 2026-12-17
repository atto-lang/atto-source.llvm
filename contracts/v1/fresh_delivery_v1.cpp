#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <openssl/sha.h>
using U=std::uint64_t;
using Bytes=std::vector<unsigned char>;
using Tag=std::array<unsigned char,32>;
using Fields=std::array<U,16>;
constexpr std::string_view domain{"atto.outbox.fresh.v1\0",21};
constexpr std::size_t off=domain.size()+128;
static void put(Bytes& b,U n,unsigned len){for(unsigned i=len;i>0;--i)b.push_back(static_cast<unsigned char>(n>>(8*(i-1))));}
static U get(std::span<const unsigned char> b){U n=0;for(auto v:b)n=(n<<8)|v;return n;}
static Tag hash(std::span<const unsigned char> b){Tag t{};if(!SHA256(b.data(),b.size(),t.data()))std::abort();return t;}
static Tag sign(const Tag& k,std::span<const unsigned char> b){Tag t{};unsigned n=0;if(!HMAC(EVP_sha256(),k.data(),static_cast<int>(k.size()),b.data(),b.size(),t.data(),&n)||n!=t.size())std::abort();return t;}
static Bytes encode(const Fields& f,const Tag& id,std::span<const unsigned char> p){if(p.empty()||p.size()>4096)std::abort();Bytes b(domain.begin(),domain.end());for(auto n:f)put(b,n,8);b.insert(b.end(),id.begin(),id.end());const auto h=hash(p);b.insert(b.end(),h.begin(),h.end());put(b,p.size(),4);b.insert(b.end(),p.begin(),p.end());return b;}
static bool verify(const Tag& key,std::span<const unsigned char> b,std::span<const unsigned char> tag,Fields& fields){if(b.size()<off+69||b.size()>off+4164||tag.size()!=32||!std::equal(domain.begin(),domain.end(),b.begin()))return false;const auto t=sign(key,b);if(CRYPTO_memcmp(t.data(),tag.data(),32)!=0)return false;const auto p=b.subspan(off+68);const auto h=hash(p);if(get(b.subspan(off+64,4))!=p.size()||CRYPTO_memcmp(h.data(),b.data()+off+32,32)!=0)return false;for(unsigned i=0;i<16;++i)fields[i]=get(b.subspan(domain.size()+i*8,8));return true;}
// Predicate oracle only. A native recipient must run this with its authority read and effect in one transaction.
static bool eligible(const Fields& expected,const Fields& actual,U now,U high,bool allowed){return allowed&&now>=high&&std::equal(expected.begin(),expected.begin()+14,actual.begin())&&actual[14]<=now&&now<actual[15]&&actual[15]-actual[14]<=5;}
int main(){Tag key{},id{};key.fill(0x42);id.fill(1);const Bytes p{'e','f','f','e','c','t'};const Fields initial{1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,20};const auto b=encode(initial,id,p);const auto t=sign(key,b);const Tag golden{0xc8,0xf3,0x4b,0x0e,0xe3,0xd8,0xf3,0xbe,0x74,0x28,0xde,0x77,0x8c,0xeb,0x25,0x2b,0x60,0xd6,0x5b,0xe0,0xa4,0x51,0x33,0x3a,0x76,0x1d,0x73,0x32,0x9d,0x3f,0xac,0xdf};unsigned checks=0,tampers=0,timing=0;auto require=[&](bool yes){++checks;if(!yes)std::abort();};Fields f{};require(t==golden);require(verify(key,b,t,f)&&f==initial);require(eligible(initial,f,16,15,true));for(unsigned i=0;i<14;++i){auto altered=f;++altered[i];require(!eligible(initial,altered,16,15,true));}require(!eligible(initial,f,16,15,false));for(std::size_t i=0;i<b.size();++i)for(unsigned bit=0;bit<8;++bit){auto m=b;m[i]^=static_cast<unsigned char>(1u<<bit);require(!verify(key,m,t,f));++tampers;}for(std::size_t i=0;i<t.size();++i)for(unsigned bit=0;bit<8;++bit){auto m=t;m[i]^=static_cast<unsigned char>(1u<<bit);require(!verify(key,b,m,f));++tampers;}for(U i=14;i<=18;++i)for(U e=14;e<=23;++e)for(U n=14;n<=23;++n){auto c=initial;c[14]=i;c[15]=e;const auto frame=encode(c,id,p);require(verify(key,frame,sign(key,frame),f));require(eligible(initial,f,n,15,true)==(n>=15&&i<=n&&n<e&&e-i<=5));++timing;}auto upper=initial;std::fill_n(upper.begin(),14,UINT64_MAX);auto ub=encode(upper,id,p);require(verify(key,ub,sign(key,ub),f)&&eligible(upper,f,16,15,true));auto bad=ub;bad[off+32]^=1;require(!verify(key,bad,sign(key,bad),f));ub.pop_back();require(!verify(key,ub,sign(key,ub),f));require(tampers==2040&&timing==500);std::cout<<"FRESH_NATIVE_PASS checks="<<checks<<" timing="<<timing<<" tamper="<<tampers<<'\n';}
