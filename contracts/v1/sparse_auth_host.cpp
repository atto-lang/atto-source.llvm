#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <span>

enum class Kind : unsigned { User, Session, Tenant, Policy };
enum class Decision { Invalid, CheckAuthority, ClaimsEligible };
struct Floor { Kind kind; std::uint64_t id, version; };
struct Certificate { std::uint64_t generation, cursor, issued, expires; bool authenticated; };
using Tuple = std::array<std::uint64_t,4>;
// Fixed-capacity host reference. Trusted adapter owns canonical identity, authentication,
// complete snapshots and clock trust. Single-owner access; no crypto or guest lowering.
template<std::size_t N> class Cache {
    std::array<Floor,N> entries{};
    std::size_t count=0;
    std::uint64_t generation, cursor, last_now=0;
    bool ready;
    static constexpr auto max=std::numeric_limits<std::uint64_t>::max();
    std::size_t find(Kind k,std::uint64_t id) const {
        for(std::size_t i=0;i<count;++i) if(entries[i].kind==k && entries[i].id==id) return i;
        return count;
    }
    static bool valid(Kind k) { return static_cast<unsigned>(k)<4; }
public:
    Cache(std::uint64_t gen,std::uint64_t seq,std::span<const Floor> snapshot,bool verified)
        :generation(gen),cursor(seq),ready(verified && seq!=max && snapshot.size()<=N) {
        if(ready) for(auto f:snapshot) {
            if(!valid(f.kind) || find(f.kind,f.id)!=count) {ready=false;break;}
            entries[count++]=f;
        }
    }
    bool apply(std::uint64_t gen,std::uint64_t seq,Floor f,bool authenticated) {
        const auto i=find(f.kind,f.id);
        if(!ready || !authenticated || gen!=generation || cursor==max || seq!=cursor+1 || !valid(f.kind)
            || (i<count && f.version<entries[i].version) || (i==count && count==N)) {ready=false;return false;}
        entries[i]=f;if(i==count) ++count;cursor=seq;if(seq==max) ready=false;return true;
    }
    bool recover(std::uint64_t gen,std::uint64_t seq,std::span<const Floor> snapshot,bool verified,bool clock_trusted,std::uint64_t now) {
        if(ready || !verified || !clock_trusted || now<last_now || gen<=generation) return false;
        Cache candidate(gen,seq,snapshot,true);
        if(!candidate.ready) return false;
        for(std::size_t i=0;i<count;++i) {
            const auto j=candidate.find(entries[i].kind,entries[i].id);
            if(j==candidate.count || candidate.entries[j].version<entries[i].version) return false;
        }
        candidate.last_now=now;*this=candidate;return true;
    }
    Decision check(Tuple ids,Tuple versions,bool envelope,bool strong,Certificate cert,std::uint64_t now) {
        if(now<last_now) ready=false;
        else last_now=now;
        if(!envelope) return Decision::Invalid;
        if(strong || !ready || !cert.authenticated || cert.generation!=generation || cert.cursor!=cursor
            || now<cert.issued || now>=cert.expires) return Decision::CheckAuthority;
        for(unsigned k=0;k<4;++k) {
            const auto i=find(static_cast<Kind>(k),ids[k]);
            if(i<count && versions[k]<entries[i].version) return Decision::CheckAuthority;
        }
        return Decision::ClaimsEligible;
    }
};
#ifndef ATTO_AUTH_CACHE_NO_MAIN
int main() {
    unsigned checks=0;
    const auto require=[&](bool x){++checks;if(!x) std::abort();};
    const Tuple ids{7,7,7,7}, zero{}, one{1,1,1,1}, two{2,2,2,2}, three{3,3,3,3};
    const auto cert=[](std::uint64_t gen,std::uint64_t cursor){return Certificate{gen,cursor,10,20,true};};
    for(unsigned k=0;k<4;++k) {
        Cache<4> c(1,0,{},true);
        require(c.check(ids,zero,true,false,cert(1,0),10)==Decision::ClaimsEligible);
        require(c.apply(1,1,{static_cast<Kind>(k),7,2},true));
        require(c.check(ids,two,true,false,cert(1,0),11)==Decision::CheckAuthority);
        require(c.check(ids,one,true,false,cert(1,1),11)==Decision::CheckAuthority);
        require(c.check(ids,two,true,false,cert(1,1),11)==Decision::ClaimsEligible);
        require(c.check(ids,two,true,true,cert(1,1),11)==Decision::CheckAuthority);
    }
    for(std::uint64_t now=9;now<=21;++now) {
        Cache<4> c(1,0,{},true);
        require((c.check(ids,zero,true,false,cert(1,0),now)==Decision::ClaimsEligible)==(now>=10 && now<20));
    }
    const std::array<Floor,1> old{{{Kind::User,7,2}}}, lower{{{Kind::User,7,1}}}, newer{{{Kind::User,7,3}}};
    Cache<4> c(1,1,old,true);
    require(c.check(ids,two,true,false,cert(1,1),11)==Decision::ClaimsEligible);
    require(!c.apply(1,3,{Kind::User,7,3},true));
    require(!c.recover(1,1,old,true,true,12));
    require(!c.recover(2,0,{},true,true,12));
    require(!c.recover(2,0,lower,true,true,12));
    require(!c.recover(2,0,old,false,true,12));
    require(!c.recover(2,0,old,true,false,12));
    require(!c.recover(2,0,old,true,true,10));
    require(c.recover(2,0,newer,true,true,12));
    require(c.check(ids,three,true,false,cert(1,0),12)==Decision::CheckAuthority);
    require(c.check(ids,two,true,false,cert(2,0),12)==Decision::CheckAuthority);
    require(c.check(ids,three,true,false,cert(2,0),12)==Decision::ClaimsEligible);
    Cache<1> full(1,0,{},true);
    require(full.apply(1,1,{Kind::User,7,2},true));
    require(!full.apply(1,2,{Kind::Session,7,2},true));
    require(full.check(ids,two,true,false,cert(1,1),11)==Decision::CheckAuthority);
    Cache<1> exhausted(1,UINT64_MAX-1,{},true);
    require(exhausted.apply(1,UINT64_MAX,{Kind::User,7,2},true));
    require(exhausted.check(ids,two,true,false,cert(1,UINT64_MAX),10)==Decision::CheckAuthority);
    // Match Rust/Cranelift/Java recovery vectors at unsigned boundaries.
    for(unsigned mask=0;mask<16;++mask) {
        std::array<Floor,4> fs{};
        Tuple versions{};
        for(unsigned i=0;i<4;++i) {
            versions[i]=(mask&(1u<<i)) ? UINT64_MAX : (std::uint64_t{1}<<63);
            fs[i]={static_cast<Kind>(i),7,versions[i]};
        }
        for(unsigned omitted=0;omitted<4;++omitted) {
            Cache<4> t(1,0,fs,true);
            require(!t.apply(1,2,{fs[omitted].kind,7,UINT64_MAX},true));
            std::array<Floor,3> partial{};
            unsigned j=0;
            for(unsigned i=0;i<4;++i) if(i!=omitted) partial[j++]=fs[i];
            require(!t.recover(2,0,partial,true,true,10));
            auto rollback=fs;
            --rollback[omitted].version;
            require(!t.recover(2,0,rollback,true,true,10));
            require(t.recover(2,0,fs,true,true,10));
            auto stale=versions;
            --stale[omitted];
            require(t.check(ids,stale,true,false,cert(2,0),10)==Decision::CheckAuthority);
            require(t.check(ids,versions,true,false,cert(2,0),10)==Decision::ClaimsEligible);
        }
    }
    std::cout<<"SPARSE_AUTH_NATIVE_HOST_PASS checks="<<checks<<'\n';
}
#endif
