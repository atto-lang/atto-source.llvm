// Standalone fixed-root reference; no production compiler or concurrent ownership claim.
#include <array>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <optional>
struct Token { unsigned slot; std::uint64_t gen; bool operator==(const Token&) const = default; };
struct Root { std::uint64_t gen=0; int cell=-1; bool operator==(const Root&) const = default; };
struct Cell { unsigned refs=0; std::uint64_t value=0; bool operator==(const Cell&) const = default; };
struct Arena {
    std::array<Root,4> roots{};
    std::array<Cell,4> cells{};
    bool operator==(const Arena&) const = default;
    bool live(Token t) const { return t.slot<roots.size() && roots[t.slot].cell>=0 && roots[t.slot].gen==t.gen; }
    bool empty(unsigned d) const { return d<roots.size() && roots[d].cell<0 && roots[d].gen<UINT64_MAX; }
    Token publish(unsigned d,int c) { auto& r=roots[d]; ++r.gen; r.cell=c; return {d,r.gen}; }
    std::optional<Token> issue(unsigned d,std::uint64_t value) {
        if(!empty(d)) return {};
        for(unsigned c=0;c<cells.size();++c) if(!cells[c].refs) { cells[c]={1,value}; return publish(d,int(c)); }
        return {};
    }
    std::optional<Token> pin(Token t,unsigned d) {
        if(!live(t)||!empty(d)) return {};
        int c=roots[t.slot].cell; ++cells[c].refs; return publish(d,c);
    }
    void release_known(Token t) { auto& r=roots[t.slot]; auto& c=cells[r.cell]; r.cell=-1; if(--c.refs==0)c.value=0; }
    std::optional<std::uint64_t> read(Token t) const { if(!live(t)) return {}; return cells[roots[t.slot].cell].value; }
    // Validate the entire plan before any publication or decrement.
    std::optional<Token> settle(Token source,unsigned dst,const std::array<Token,4>& cleanup,unsigned n) {
        if(!live(source)||!empty(dst)||n>cleanup.size()) return {};
        unsigned seen=0;
        for(unsigned i=0;i<n;++i) {
            Token t=cleanup[i];
            if(!live(t)||t==source) return {};
            unsigned bit=1U<<t.slot;
            if(seen&bit) return {};
            seen|=bit;
        }
        auto result=publish(dst,roots[source.slot].cell);
        roots[source.slot].cell=-1;
        for(unsigned i=n;i>0;--i) release_known(cleanup[i-1]);
        return result;
    }
    bool invariant() const {
        std::array<unsigned,4> count{};
        for(auto r:roots) if(r.cell>=0) { if(unsigned(r.cell)>=cells.size())return false; ++count[r.cell]; }
        for(unsigned c=0;c<cells.size();++c) if(count[c]!=cells[c].refs || (!count[c]&&cells[c].value!=0))return false;
        return true;
    }
};
int main(){
    unsigned admitted=0,rejected=0;
    // Three live roots, one empty destination. Each cleanup item can be a
    // valid live root, stale generation, empty root, or out-of-range root.
    for(unsigned layout=0;layout<4;++layout) for(unsigned src=0;src<5;++src)
    for(unsigned dst=0;dst<5;++dst) for(unsigned n=0;n<=4;++n) {
        unsigned cases=1;for(unsigned j=0;j<n;++j)cases*=7;
        for(unsigned code=0;code<cases;++code){
            Arena a;auto t0=*a.issue(0,0);auto t1=layout&1?*a.pin(t0,1):*a.issue(1,11);
            auto t2=layout&2?*a.pin(t0,2):*a.issue(2,22);
            std::array<Token,7> pool{t0,t1,t2,Token{0,0},Token{3,0},Token{4,1},Token{1,0}};
            Token source=pool[src];std::array<Token,4> cleanup{};unsigned digits=code;
            for(unsigned j=0;j<n;++j){cleanup[j]=pool[digits%7];digits/=7;}
            Arena before=a;bool expected=src<3&&dst==3;unsigned mask=0;
            for(unsigned j=0;j<n;++j){auto t=cleanup[j];if(t.slot>=3||t.gen!=1||t==source||(mask&(1U<<t.slot)))expected=false;else mask|=1U<<t.slot;}
            auto value=a.read(source);auto result=a.settle(source,dst,cleanup,n);
            assert(bool(result)==expected);assert(a.invariant());
            if(!result){assert(a==before);++rejected;continue;}
            ++admitted;assert(a.read(*result)==value);assert(!a.live(source));
            for(unsigned j=0;j<3;++j)if(j!=src)assert(a.live(pool[j])==!(mask&(1U<<j)));
        }
    }
    Arena exhausted;auto source=*exhausted.issue(0,9);exhausted.roots[3].gen=UINT64_MAX;
    auto before=exhausted;assert(!exhausted.settle(source,3,{},0));assert(exhausted==before);
    std::cout<<"PASS admitted="<<admitted<<" rejected="<<rejected<<'\n';
}
