// Standalone host reference: inline storage reuse, not production compiler lowering.
#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <optional>

struct Token { unsigned slot; std::uint64_t generation; bool operator==(const Token&) const = default; };
struct Lease { Token token; unsigned slot; std::uint64_t generation; bool operator==(const Lease&) const = default; };
class Arena {
    enum class State { vacant, pending, claimed, discharged, retired };
    struct Cell {
        State state=State::vacant;
        std::uint64_t generation=0, lease_sequence=0, payload=0;
        std::array<std::uint64_t,3> pins{};
        std::optional<Token> parent;
    };
    std::array<Cell,4> cells{};
    std::uint64_t generation_limit, lease_limit;
    Cell* lookup(Token t) {
        if(t.slot>=cells.size()) return nullptr;
        auto& c=cells[t.slot];
        return c.state!=State::vacant && c.generation==t.generation ? &c : nullptr;
    }
    void reclaim(Cell& c) {
        if(c.state!=State::retired) return;
        for(auto pin:c.pins) if(pin) return;
        c.payload=0; c.parent.reset(); c.state=State::vacant;
    }
public:
    // Tokens are arena-local; cross-arena identity is outside this reference.
    explicit Arena(std::uint64_t g=UINT64_MAX,std::uint64_t l=UINT64_MAX):generation_limit(g),lease_limit(l) {}
    Arena(const Arena&)=delete;
    Arena& operator=(const Arena&)=delete;
    std::optional<Token> issue(std::uint64_t payload,std::optional<Token> parent={}) {
        if(parent) { auto* p=lookup(*parent); if(!p || (p->state!=State::pending && p->state!=State::claimed)) return {}; }
        for(unsigned i=0;i<cells.size();++i) {
            auto& c=cells[i];
            if(c.state!=State::vacant || c.generation>=generation_limit) continue;
            ++c.generation; c.lease_sequence=0; c.payload=payload; c.parent=parent;
            c.state=State::pending;
            return Token{i,c.generation};
        }
        return {};
    }
    std::optional<Lease> pin(Token t) {
        auto* c=lookup(t);
        if(!c || c->state==State::retired || c->lease_sequence>=lease_limit) return {};
        for(unsigned i=0;i<c->pins.size();++i) if(!c->pins[i]) {
            c->pins[i]=++c->lease_sequence; return Lease{t,i,c->pins[i]};
        }
        return {};
    }
    std::optional<std::uint64_t> read(Lease l) {
        auto* c=lookup(l.token);
        if(!c || l.slot>=c->pins.size() || !l.generation || c->pins[l.slot]!=l.generation) return {};
        return c->payload;
    }
    bool release(Lease l) {
        if(!read(l)) return false;
        auto* c=lookup(l.token); c->pins[l.slot]=0; reclaim(*c); return true;
    }
    bool claim(Token t) { auto* c=lookup(t); if(!c || c->state!=State::pending) return false; c->state=State::claimed; return true; }
    bool discharge(Token t,bool disposition) { auto* c=lookup(t); if(!c || c->state!=State::claimed || !disposition) return false; c->state=State::discharged; return true; }
    bool retire(Token t) {
        auto* c=lookup(t); if(!c || c->state!=State::discharged) return false;
        for(const auto& child:cells) if(child.state!=State::vacant && child.parent==t) return false;
        c->state=State::retired; reclaim(*c); return true;
    }
    unsigned occupied() const { unsigned n=0; for(const auto& c:cells) if(c.state!=State::vacant) ++n; return n; }
};
static void finish(Arena& a,Token t) { assert(a.claim(t)); assert(!a.discharge(t,false)); assert(a.discharge(t,true)); }
int main() {
    unsigned configurations=0;
    for(unsigned mask=0;mask<8;++mask) for(unsigned order=0;order<64;++order) {
        std::array<unsigned,3> permutation{}; unsigned seen=0;
        for(unsigned i=0;i<3;++i) { permutation[i]=(order>>(2*i))&3U; seen|=1U<<permutation[i]; }
        if(seen!=7) continue;
        Arena a; auto t=*a.issue(0); std::array<std::optional<Lease>,3> leases{};
        for(unsigned i=0;i<3;++i) if(mask&(1U<<i)) leases[i]=a.pin(t);
        finish(a,t); assert(a.retire(t)); assert(!a.pin(t));
        unsigned remaining=mask;
        assert(a.occupied()==unsigned(remaining!=0));
        for(auto i:permutation) if(leases[i]) {
            assert(a.read(*leases[i])==0); assert(a.release(*leases[i]));
            assert(!a.release(*leases[i])); remaining&=~(1U<<i);
            assert(a.occupied()==unsigned(remaining!=0));
        }
        auto next=*a.issue(99); assert(next.slot==t.slot && next.generation!=t.generation);
        assert(!a.claim(t)); for(auto lease:leases) if(lease) assert(!a.read(*lease));
        finish(a,next); assert(a.retire(next)); ++configurations;
    }
    Arena a; auto primary=*a.issue(10); auto child=*a.issue(20,primary);
    auto lease=*a.pin(child); finish(a,primary); finish(a,child);
    assert(!a.retire(primary)); assert(a.retire(child)); assert(!a.retire(primary));
    assert(a.read(lease)==20); assert(a.release(lease)); assert(a.retire(primary)); assert(a.occupied()==0);
    Arena b(10000,2); std::optional<Lease> stale;
    for(unsigned i=0;i<10000;++i) {
        auto t=*b.issue(i); auto first=*b.pin(t); assert(b.release(first)); auto second=*b.pin(t);
        assert(!b.read(first)); assert(!b.pin(t)); if(stale) assert(!b.read(*stale));
        finish(b,t); assert(b.retire(t)); assert(b.occupied()==1); assert(b.read(second)==i);
        assert(b.release(second)); assert(b.occupied()==0); stale=second;
    }
    Arena bounded(1,1); for(unsigned i=0;i<4;++i) {auto t=*bounded.issue(i);finish(bounded,t);assert(bounded.retire(t));}
    assert(!bounded.issue(0));
    std::cout << "PASS configurations=" << configurations << " reuse=10000\n";
}
