#include "MultiPoolConstructedArrayV1.hpp"
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <limits>
#include <string_view>
using namespace atto_multi_pool_v1;
using L = Ledger<1, 3>;
static void need(bool b) { if (!b) std::abort(); }
struct Context {
    L& ledger;
    std::uint64_t debt, bytes;
    std::size_t fail, attempts=0, completed=0, destroyed=0, children=0;
    std::array<std::size_t, 8> order{};
    bool released=false, fail_backing=false;
    std::size_t allocations=0, releases=0;
};
struct Backing {
    Context& c;
    void* allocate(std::size_t n) noexcept {
        need(n==c.bytes && c.ledger.used()[0]==c.debt+c.bytes);
        ++c.allocations;
        return c.fail_backing ? nullptr : std::malloc(n);
    }
    void release(void* p) noexcept {
        need(p && !c.released && c.children==0 && c.completed==c.destroyed);
        need(c.ledger.used()[0]==c.debt+c.bytes);
        for (std::size_t i=0;i<c.destroyed;++i) need(c.order[i]==c.completed-1-i);
        std::free(p);c.released=true;++c.releases;
    }
};
struct Child {
    Context& c;
    void* p;
    explicit Child(Context& x):c(x),p(std::malloc(17)) { if(!p) throw std::bad_alloc();++c.children; }
    ~Child() noexcept { need(c.children>0);std::free(p);--c.children; }
    Child(const Child&)=delete; Child& operator=(const Child&)=delete;
};
struct Object {
    Context& c;
    std::size_t id;
    Child child;
    Object(Context& x,std::size_t i):c(x),id(i),child(x) {
        need(c.ledger.used()[0]==c.debt+c.bytes);
        need(c.attempts++==id);
        if(id==c.fail) throw std::runtime_error("injected constructor fault");
        ++c.completed;
    }
    ~Object() noexcept {
        need(c.ledger.used()[0]==c.debt+c.bytes);
        need(c.destroyed<c.completed && c.destroyed<c.order.size());
        c.order[c.destroyed++]=id;
    }
    Object(const Object&)=delete; Object& operator=(const Object&)=delete;
};
using Array = ConstructedArray<Object,3,Backing>;
static_assert(!std::is_move_constructible_v<Array> && !std::is_copy_constructible_v<Array>);
int main(int argc,char** argv){
    const bool trace=argc==2 && std::string_view(argv[1])=="--trace";
    need(argc==1 || trace);
    unsigned cases=0, constructor_faults=0, caller_faults=0, admitted=0, rejected=0;
    // Sixteen repetitions, all nonempty lengths and all failed prefix indices;
    // held peer debt, exact/insufficient capacity, allocator rejection,
    // and a caller exception after successful initialization.
    for(unsigned rep=0;rep<16;++rep)for(std::size_t n=1;n<=8;++n)
    for(std::size_t fail=0;fail<=n;++fail)for(unsigned mode=0;mode<5;++mode){
        const std::uint64_t bytes=n*sizeof(Object), debt=rep%2?13:0;
        L ledger({debt+bytes-(mode==1?1:0)});
        auto peer=ledger.reserve({debt});need(peer.has_value());
        auto second=mode==3?ledger.reserve({0}):std::optional<L::Receipt>{};
        auto third=mode==3?ledger.reserve({0}):std::optional<L::Receipt>{};
        if(mode==3)need(second&&third);
        Context c{ledger,debt,bytes,fail};c.fail_backing=mode==2;
        Backing b{c};
        bool threw=false;
        try {
            Array arr(ledger,b,n,[&](std::size_t i){return Object(c,i);});
            if(mode==1||mode==2||mode==3){
                need(!arr.valid()&&arr.size()==0&&!arr.at(0));++rejected;
            } else {
                need(fail==n&&arr.valid()&&arr.size()==n&&c.children==n);
                for(std::size_t i=0;i<n;++i)need(arr.at(i)&&arr.at(i)->id==i);
                need(!arr.at(n)&&!arr.at(std::numeric_limits<std::size_t>::max()));
                need(ledger.used()[0]==debt+bytes);++admitted;
                if(mode==4){++caller_faults;throw std::runtime_error("caller fault");}
            }
        } catch(const std::runtime_error&){
            threw=true;
            need(mode==0||mode==4);
            if(fail<n)++constructor_faults;
        }
        bool allocated=mode==0||mode==4;
        need(threw==(allocated&&(fail<n||mode==4)));
        need(c.children==0&&c.completed==c.destroyed&&ledger.used()[0]==debt);
        need(c.releases==static_cast<unsigned>(allocated)&&c.released==allocated);
        need(c.allocations==static_cast<unsigned>(allocated||mode==2));
        need(c.attempts==(allocated?(fail<n?fail+1:n):0));
        need(c.completed==(allocated?fail:0));
        if(trace){
            std::printf("%u\t%zu\t%zu\t%u\t%zu\t%zu\t%zu\t%zu\t%zu\t%d\t%llu\t",rep,n,fail,mode,c.allocations,c.attempts,c.completed,c.destroyed,c.releases,threw,static_cast<unsigned long long>(ledger.used()[0]));
            for(std::size_t i=0;i<c.destroyed;++i)std::putchar(static_cast<int>('0'+c.order[i]));
            std::putchar('\n');
        }
        if(third)need(ledger.acknowledge_reclaim(*third));
        if(second)need(ledger.acknowledge_reclaim(*second));
        need(ledger.acknowledge_reclaim(*peer)&&ledger.used()[0]==0);
        ++cases;
    }
    // Zero/overflow cannot reserve or call factory, even with a huge ledger cap.
    L ledger({std::numeric_limits<std::uint64_t>::max()});Context c{ledger,0,0,0};Backing b{c};
    for(auto n:{std::size_t{0},std::numeric_limits<std::size_t>::max()/sizeof(Object)+1}){
        Array a(ledger,b,n,[&](std::size_t i){return Object(c,i);});need(!a.valid()&&!a.at(0));
    }
    need(c.allocations==0&&c.attempts==0&&ledger.used()[0]==0);
    if(!trace)std::printf("CBC_PARTIAL_INIT_PASS cases=%u constructor_faults=%u caller_faults=%u admitted=%u rejected=%u controls=2\n",cases,constructor_faults,caller_faults,admitted,rejected);
}
