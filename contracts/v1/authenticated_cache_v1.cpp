#define ATTO_AUTH_CACHE_NO_MAIN
#include "sparse_auth_host.cpp"
#include <algorithm>
#include <openssl/crypto.h>
#include <openssl/hmac.h>
#include <string_view>

// Trusted, single-owner host adapter. No guest API, key provisioning, restart
// attestation, or production allocation guarantee. Inputs must not race mutation.
using KeyBytes = std::array<unsigned char,32>;
using Tag = std::array<unsigned char,32>;
constexpr std::string_view event_domain{"atto.auth.event.v1\0",19};
constexpr std::string_view cert_domain{"atto.auth.cert.v1\0",18};
template<std::size_t N> using Fields = std::array<std::uint64_t,N>;
template<std::size_t N> using Frame = std::array<unsigned char,N>;
template<std::size_t N, std::size_t D> Frame<D+8*N> encode(std::string_view domain,Fields<N> fields) {
    Frame<D+8*N> b{};
    if(domain.size()!=D) std::abort();
    std::copy(domain.begin(),domain.end(),b.begin());
    for(std::size_t i=0;i<N;++i) for(unsigned j=0;j<8;++j)
        b[D+8*i+j]=static_cast<unsigned char>(fields[i]>>(56-8*j));
    return b;
}
static bool sign(const KeyBytes& key,std::span<const unsigned char> b,Tag& tag) {
    unsigned len=0;
    return HMAC(EVP_sha256(),key.data(),static_cast<int>(key.size()),b.data(),b.size(),tag.data(),&len)!=nullptr && len==tag.size();
}
template<std::size_t N,std::size_t D> bool verify(const KeyBytes& key,std::span<const unsigned char> bytes,
        std::span<const unsigned char> tag,std::string_view domain,Fields<N>& out) {
    if(bytes.size()!=D+8*N || tag.size()!=32 || domain.size()!=D) return false;
    Frame<D+8*N> b{}; Tag supplied{},expected{};
    std::copy(bytes.begin(),bytes.end(),b.begin());std::copy(tag.begin(),tag.end(),supplied.begin());
    if(!std::equal(domain.begin(),domain.end(),b.begin()) || !sign(key,b,expected) ||
        CRYPTO_memcmp(supplied.data(),expected.data(),expected.size())!=0) return false;
    for(std::size_t i=0;i<N;++i) {out[i]=0;for(unsigned j=0;j<8;++j) out[i]=(out[i]<<8)|b[D+8*i+j];}
    return true;
}
template<std::size_t N> class AuthCache {
    Cache<N> cache;
    const KeyBytes key;
    const std::uint64_t issuer,tenant,revision,min_issued,max_ttl;
    bool anchored;
public:
    AuthCache(KeyBytes k,std::uint64_t iss,std::uint64_t ten,std::uint64_t gen,std::uint64_t cur,
        std::uint64_t rev,std::uint64_t anchor,std::uint64_t ttl,bool trusted_snapshot_and_anchor)
        :cache(gen,cur,{},trusted_snapshot_and_anchor),key(k),issuer(iss),tenant(ten),revision(rev),
         min_issued(anchor),max_ttl(ttl),anchored(trusted_snapshot_and_anchor) {}
    bool apply(std::span<const unsigned char> bytes,std::span<const unsigned char> tag) {
        Fields<7> f{};
        const bool ok=anchored && verify<7,19>(key,bytes,tag,event_domain,f) && f[0]==issuer && f[1]==tenant && f[4]<4 && (f[4]!=2 || f[5]==tenant);
        if(!ok) {anchored=false;return false;}
        const bool applied=cache.apply(f[2],f[3],{static_cast<Kind>(f[4]),f[5],f[6]},true);
        if(!applied) anchored=false;
        return applied;
    }
    Decision check(Tuple ids,Tuple versions,bool envelope,bool strong,std::span<const unsigned char> bytes,
        std::span<const unsigned char> tag,std::uint64_t now,bool clock_trusted) {
        if(!clock_trusted) anchored=false;
        Fields<8> f{};
        const bool ok=anchored && verify<8,18>(key,bytes,tag,cert_domain,f) && f[0]==issuer && f[1]==tenant && f[4]==revision &&
            f[7]==15 && f[5]>=min_issued && f[5]<=now && now<f[6] && f[6]-f[5]<=max_ttl;
        return cache.check(ids,versions,envelope && ids[2]==tenant,strong,{f[2],f[3],f[5],f[6],ok},now);
    }
};
int main(){
    KeyBytes k{};k.fill(0x42);KeyBytes wrong{};wrong.fill(0x24);
    unsigned checks=0,tamper=0,timing=0,accepted=0;
    auto require=[&](bool b){++checks;if(!b)std::abort();};
    auto tag=[&](const KeyBytes& key,auto const& bytes){Tag t{};require(sign(key,bytes,t));return t;};
    const Tuple ids{7,8,2,9},zero{},one{1,1,1,1};
    const auto cert=[](std::uint64_t cursor,std::uint64_t issued=10,std::uint64_t expires=15){return encode<8,18>(cert_domain,{1,2,3,cursor,5,issued,expires,15});};
    const auto make=[&](bool anchored=true){return AuthCache<4>(k,1,2,3,4,5,10,5,anchored);};
    const auto frame=cert(4);const auto t=tag(k,frame);
    const std::array<unsigned char,32> golden{0x02,0x9d,0xb6,0x0e,0xa1,0x32,0x98,0xab,0x52,0x2e,0x78,0x32,0xab,0x3e,0xed,0x2f,0x30,0xb0,0xd9,0x64,0xff,0xb0,0xdc,0xff,0x1d,0x85,0xdb,0x96,0x00,0xed,0xc3,0xed};
    require(t==golden);
    for(unsigned scope=0;scope<4;++scope){
        auto c=make();require(c.check(ids,zero,true,false,frame,t,12,true)==Decision::ClaimsEligible);
        auto e=encode<7,19>(event_domain,{1,2,3,5,scope,ids[scope],1});
        require(c.apply(e,tag(k,e)));require(c.check(ids,one,true,false,frame,t,12,true)==Decision::CheckAuthority);
        auto fresh=cert(5);auto ft=tag(k,fresh);require(c.check(ids,zero,true,false,fresh,ft,12,true)==Decision::CheckAuthority);
        require(c.check(ids,one,true,false,fresh,ft,12,true)==Decision::ClaimsEligible);
        require(c.check(ids,one,true,true,fresh,ft,12,true)==Decision::CheckAuthority);
        require(!c.apply(e,tag(k,e)));require(c.check(ids,one,true,false,fresh,ft,12,true)==Decision::CheckAuthority);
    }
    for(std::uint64_t i=8;i<=16;++i)for(std::uint64_t e=8;e<=22;++e)for(std::uint64_t n=8;n<=22;++n){
        auto c=make();auto b=cert(4,i,e);bool got=c.check(ids,zero,true,false,b,tag(k,b),n,true)==Decision::ClaimsEligible;
        require(got==(i>=10 && n>=i && n<e && e-i<=5));++timing;if(got)++accepted;
    }
    for(std::size_t i=0;i<frame.size();++i)for(unsigned bit=0;bit<8;++bit){auto b=frame;b[i]^=static_cast<unsigned char>(1u<<bit);auto c=make();require(c.check(ids,zero,true,false,b,t,12,true)==Decision::CheckAuthority);++tamper;}
    for(std::size_t i=0;i<t.size();++i)for(unsigned bit=0;bit<8;++bit){auto m=t;m[i]^=static_cast<unsigned char>(1u<<bit);auto c=make();require(c.check(ids,zero,true,false,frame,m,12,true)==Decision::CheckAuthority);++tamper;}
    auto c=make(false);require(c.check(ids,zero,true,false,frame,t,12,true)==Decision::CheckAuthority);
    auto d=make();require(d.check(ids,zero,true,false,frame,t,13,true)==Decision::ClaimsEligible);require(d.check(ids,zero,true,false,frame,t,12,true)==Decision::CheckAuthority);require(d.check(ids,zero,true,false,frame,t,14,true)==Decision::CheckAuthority);
    auto f=make();require(f.check(ids,zero,true,false,frame,t,12,false)==Decision::CheckAuthority);require(f.check(ids,zero,true,false,frame,t,12,true)==Decision::CheckAuthority);
    auto g=make();auto other=ids;other[2]=99;require(g.check(other,zero,true,false,frame,t,12,true)==Decision::Invalid);
    auto h=make();auto e=encode<7,19>(event_domain,{1,2,3,5,0,7,1});require(!h.apply(e,tag(wrong,e)));require(!h.apply(e,tag(k,e)));
    require(timing==2025 && accepted==105 && tamper==912);
    std::cout<<"NATIVE_AUTH_INTEGRATION_PASS checks="<<checks<<" timing="<<timing<<" accepted="<<accepted<<" tamper="<<tamper<<'\n';
}
