// Host-only bounded occurrence reference; not actual Error storage or compiler lowering.
#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <optional>

enum class State { pending, claimed, discharged };
enum class Channel { thrown, raised, err };
struct Origin { Channel channel; unsigned nominal; bool operator==(const Origin&) const = default; };
struct Token { std::uint64_t owner, sequence; unsigned slot; bool operator==(const Token&) const = default; };
enum class Refusal { none, path, origin, parent, capacity, sequence };
struct Admission { std::optional<Token> token; Refusal reason; Origin original; };
struct Entry { Token token; Origin origin; State state; bool converted; std::optional<Token> parent; unsigned handler=0, site=0; };
class Ledger {
    std::array<std::optional<Entry>,4> entries{};
    const std::uint64_t owner, path, limit;
    std::uint64_t last=0;
    Entry* lookup(std::uint64_t p, Token t) {
        if (p!=path || t.owner!=owner || t.slot>=entries.size()) return nullptr;
        auto& e=entries[t.slot];
        return e && e->token==t ? &*e : nullptr;
    }
public:
    // Caller must supply distinct, non-reused owner IDs; not an authenticated capability.
    Ledger(std::uint64_t o, std::uint64_t p, std::uint64_t l):owner(o),path(p),limit(l) {}
    Ledger(const Ledger&)=delete;
    Ledger& operator=(const Ledger&)=delete;
    Admission issue(std::uint64_t p, Origin o, std::optional<Token> parent={}) {
        auto refuse=[&](Refusal r){return Admission{std::nullopt,r,o};};
        if(p!=path) return refuse(Refusal::path);
        if(parent) { auto* e=lookup(p,*parent); if(!e || e->state==State::discharged) return refuse(Refusal::parent); }
        if(o.nominal>=128) return refuse(Refusal::origin);
        unsigned i=0; while(i<entries.size() && entries[i]) ++i;
        if(i==entries.size()) return refuse(Refusal::capacity);
        if(last>=limit) return refuse(Refusal::sequence);
        Token t{owner,last+1,i};
        entries[i]=Entry{t,o,State::pending,false,parent}; last=t.sequence;
        return {t,Refusal::none,o};
    }
    bool trap(std::uint64_t p, Token t) {
        auto* e=lookup(p,t); if(!e || e->state!=State::pending || e->converted || e->origin.channel!=Channel::thrown) return false;
        e->converted=true; return true;
    }
    bool claim(std::uint64_t p, Token t, Channel c, unsigned handler, unsigned site, bool nominal_yes) {
        auto* e=lookup(p,t); if(!e || e->state!=State::pending || c!=(e->converted?Channel::err:e->origin.channel) || !nominal_yes || site>=4096 || handler>=128) return false;
        e->handler=handler; e->site=site; e->state=State::claimed; return true;
    }
    bool discharge(std::uint64_t p, Token t, unsigned handler, unsigned site, bool disposition) {
        auto* e=lookup(p,t); if(!e || e->state!=State::claimed || !disposition || e->handler!=handler || e->site!=site) return false;
        e->state=State::discharged; return true;
    }
    bool retire(std::uint64_t p, Token t) {
        auto* e=lookup(p,t); if(!e || e->state!=State::discharged) return false;
        for(const auto& child:entries) if(child && child->parent==t) return false;
        entries[t.slot].reset(); return true;
    }
    unsigned outstanding() const { unsigned n=0; for(const auto& e:entries) if(e && e->state!=State::discharged) ++n; return n; }
    std::optional<Origin> original(std::uint64_t p, Token t) { auto* e=lookup(p,t); return e?std::optional<Origin>(e->origin):std::nullopt; }
};
static void finish(Ledger& l, Token t, Channel c) {
    assert(l.claim(9,t,c,0,1,true)); assert(!l.discharge(9,t,0,1,false));
    assert(!l.discharge(9,t,0,2,true)); assert(l.discharge(9,t,0,1,true));
}
int main() {
    const Origin o{Channel::thrown,1};
    Ledger l(1,9,10000), foreign(2,9,10000);
    auto outsider=*foreign.issue(9,o).token;
    std::optional<Token> old;
    for(unsigned i=0;i<10000;++i) {
        auto t=*l.issue(9,o).token;
        assert(!l.trap(9,outsider)); if(old) assert(!l.trap(9,*old));
        assert(l.trap(9,t)); assert(!l.trap(9,t)); assert(l.original(9,t)==o);
        assert(!l.retire(9,t)); assert(!l.claim(9,t,Channel::thrown,0,1,true));
        finish(l,t,Channel::err); assert(l.retire(9,t)); assert(l.outstanding()==0); old=t;
    }
    auto exhausted=l.issue(9,o); assert(exhausted.reason==Refusal::sequence && exhausted.original==o);
    unsigned permutations=0;
    // All four-node topological forests: each node is a root or has an older parent.
    for(unsigned p1=0;p1<2;++p1) for(unsigned p2=0;p2<3;++p2) for(unsigned p3=0;p3<4;++p3) {
        const std::array<unsigned,4> parents{0,p1,p2,p3};
        for(unsigned code=0;code<256;++code) {
            std::array<unsigned,4> order{}; unsigned seen=0; bool valid=true;
            for(unsigned i=0;i<4;++i){order[i]=(code>>(2*i))&3U; unsigned bit=1U<<order[i]; if(seen&bit) valid=false; seen|=bit;}
            if(!valid) continue;
            Ledger x(3,9,8); std::array<Token,4> t{}; std::array<bool,4> present{true,true,true,true};
            for(unsigned i=0;i<4;++i) t[i]=*x.issue(9,o,parents[i]?std::optional<Token>(t[parents[i]-1]):std::nullopt).token;
            auto full=x.issue(9,o,t[0]); assert(full.reason==Refusal::capacity && full.original==o); assert(x.outstanding()==4);
            for(auto a:t) finish(x,a,Channel::thrown);
            for(unsigned target:order) {
                bool child=false; for(unsigned j=0;j<4;++j) if(present[j] && parents[j]==target+1) child=true;
                bool admitted=x.retire(9,t[target]); assert(admitted==!child);
                if(admitted) present[target]=false;
            }
            // Every survivor must still have its parent present.
            for(unsigned j=0;j<4;++j) if(present[j] && parents[j]) assert(present[parents[j]-1]);
            ++permutations;
        }
    }
    std::cout << "PASS reuse=10000 forest_orders=" << permutations << '\n';
}
