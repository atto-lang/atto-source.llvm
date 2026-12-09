// Standalone compiler-analysis reference, not LLVM lowering or guest execution.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>
using I = std::int64_t;
constexpr I low = std::numeric_limits<std::int32_t>::min();
constexpr I high = std::numeric_limits<std::int32_t>::max();
enum class C { LT, LE, GT, GE, EQ, NE };
constexpr std::array ops{C::LT,C::LE,C::GT,C::GE,C::EQ,C::NE};
struct Domain {
    I lo, hi;
    Domain(I a, I b):lo(a),hi(b) {
        if (a>b) { lo=1; hi=0; }
        else if (a<low || b>high) throw std::invalid_argument("outside i32");
    }
    bool empty() const { return lo>hi; }
    bool contains(I x) const { return lo<=x && x<=hi; }
    bool operator==(const Domain&) const = default;
    Domain meet(Domain b) const { return {std::max(lo,b.lo),std::min(hi,b.hi)}; }
    Domain hull(Domain b) const {
        if (empty()) return b;
        if (b.empty()) return *this;
        return {std::min(lo,b.lo),std::max(hi,b.hi)};
    }
    Domain refine(C op, std::int32_t k, bool truth) const {
        if (empty()) return *this;
        if (!truth) { constexpr std::array complement{C::GE,C::GT,C::LE,C::LT,C::NE,C::EQ}; op=complement[static_cast<unsigned>(op)]; }
        I a=lo,b=hi,w=k;
        switch(op) {
            case C::LT: b=std::min(b,w-1); break;
            case C::LE: b=std::min(b,w); break;
            case C::GT: a=std::max(a,w+1); break;
            case C::GE: a=std::max(a,w); break;
            case C::EQ: a=std::max(a,w); b=std::min(b,w); break;
            case C::NE: if(a==w) ++a; if(b==w) --b; break;
        }
        return {a,b};
    }
};
static bool holds(C op,I x,I k) {
    switch(op) {
        case C::LT:return x<k; case C::LE:return x<=k;
        case C::GT:return x>k; case C::GE:return x>=k;
        case C::EQ:return x==k; case C::NE:return x!=k;
    }
    std::abort();
}
static void require(bool ok) { if(!ok) { std::cerr<<"interval contract failure\n"; std::abort(); } }
int main() {
    constexpr std::array<I,13> v{low,low+1,-16,-8,-2,-1,0,1,2,8,16,high-1,high};
    std::vector<Domain> ds{{1,0}};
    for(I a:v) for(I b:v) if(a<=b) ds.emplace_back(a,b);
    std::uint64_t refinements=0,joins=0,compositions=0,exact_hulls=0;
    for(auto d:ds) {
        require(d.hull({1,0})==d && Domain(1,0).hull(d)==d);
        for(auto e:ds) for(I x:v) {
            require(d.meet(e).contains(x)==(d.contains(x)&&e.contains(x)));
            require(!(d.contains(x)||e.contains(x))||d.hull(e).contains(x));
            ++joins;
        }
        for(C op:ops) for(I k:v) for(bool truth:{false,true}) {
            auto r=d.refine(op,static_cast<std::int32_t>(k),truth);
            // A single comparison can only change membership at k. The
            // endpoints and neighbors determine the exact hull independently.
            Domain oracle(1,0);
            for(I x:{d.lo,d.hi,k-1,k,k+1}) if(d.contains(x)&&holds(op,x,k)==truth)
                oracle=oracle.hull({x,x});
            require(r==oracle); ++exact_hulls;
            for(I x:v) {
                require(!r.contains(x)||d.contains(x));
                require(!(d.contains(x)&&holds(op,x,k)==truth)||r.contains(x));
                if((op!=C::NE&&op!=C::EQ)||truth==(op==C::EQ))
                    require(r.contains(x)==(d.contains(x)&&holds(op,x,k)==truth));
                ++refinements;
                for(bool conjunction:{false,true}) {
                    auto s=conjunction==truth?r.refine(C::GE,0,truth):r.hull(d.refine(C::GE,0,truth));
                    bool p=conjunction?(holds(op,x,k)&&x>=0):(holds(op,x,k)||x>=0);
                    require(!(d.contains(x)&&p==truth)||s.contains(x));
                    ++compositions;
                }
            }
        }
    }
    require(Domain(low,high).refine(C::LT,static_cast<std::int32_t>(low),true).empty());
    require(Domain(low,high).refine(C::GT,static_cast<std::int32_t>(high),true).empty());
    require(Domain(low,high).refine(C::LT,0,true).refine(C::GE,0,true).empty());
    require(Domain(0,0).refine(C::NE,0,true).empty());
    std::cout<<"I32_INTERVAL_NATIVE_PASS refinements="<<refinements<<" joins="<<joins
        <<" compositions="<<compositions<<" exact_hulls="<<exact_hulls<<'\n';
}
