#include "OwnedReservationV1.hpp"
#include <atomic>
#include <barrier>
#include <iostream>
#include <thread>
using namespace atto_reservation_v1;
static void require(bool ok){if(!ok)throw std::runtime_error("owned reservation mismatch");}
using L=Ledger<2>;
struct ObservedBacking {
    static inline std::shared_ptr<L> ledger;
    static inline bool fail=false;
    static inline unsigned allocations=0,releases=0;
    static void* allocate(std::size_t bytes,std::size_t alignment){
        auto u=ledger->usage();require(u.charged>0&&u.reserved>=bytes);
        if(fail)throw std::bad_alloc();
        auto p=AlignedBacking::allocate(bytes,alignment);++allocations;return p;
    }
    static void release(void* p,std::size_t alignment) noexcept {
        auto u=ledger->usage();if(!u.charged||!u.reserved)std::terminate();
        AlignedBacking::release(p,alignment);++releases;
    }
};
int main(){
    using O=OwnedReservation<2,ObservedBacking>;
    std::size_t cases=0,cells=0;
    for(std::size_t a=1;a<=4096;a*=2)for(std::size_t n:{1u,2u,3u,7u}){
        auto l=std::make_shared<L>(a*n,a*n);ObservedBacking::ledger=l;
        auto r=O::make(l,a*n,a*n,a);require(bool(r)&&r->is_aligned()&&r->size()==a*n);
        require(!O::make(l,1,1,1));
        for(std::size_t i=0;i<r->size();++i){require(r->read(i)==std::byte{0});r->write(i,std::byte{0xa5});require(r->read(i)==std::byte{0xa5});++cells;}
        bool denied=false;try{r->write(r->size(),std::byte{1});}catch(const std::out_of_range&){denied=true;}require(denied);
        r.reset();auto u=l->usage();require(!u.charged&&!u.reserved);
        ObservedBacking::fail=true;bool failed=false;try{(void)O::make(l,1,a,a);}catch(const std::bad_alloc&){failed=true;}ObservedBacking::fail=false;
        u=l->usage();require(failed&&!u.charged&&!u.reserved);++cases;
    }
    ObservedBacking::ledger.reset();require(ObservedBacking::allocations==cases&&ObservedBacking::releases==cases);
    for(unsigned i=0;i<64;++i){
        auto l=std::make_shared<L>(3,8);std::barrier sync(2);bool admitted[2]{};
        auto run=[&](unsigned j){auto o=OwnedReservation<2>::make(l,2,4,4);admitted[j]=bool(o);sync.arrive_and_wait();};
        std::thread a(run,0),b(run,1);a.join();b.join();require(admitted[0]!=admitted[1]);auto u=l->usage();require(!u.charged&&!u.reserved);
    }
    auto l=std::make_shared<L>(9,16);auto p=OwnedReservation<2>::make(l,9,16,8);require(bool(p));std::weak_ptr<L> weak=l;l.reset();require(!weak.expired());p.reset();require(weak.expired());
    require(!OwnedReservation<2>::make({},1,1,1));
    l=std::make_shared<L>(16,16);require(!OwnedReservation<2>::make(l,1,1,3)&&!OwnedReservation<2>::make(l,1,3,2)&&!OwnedReservation<2>::make(l,3,2,1));
    require(cases==52&&cells==106483);std::cout<<"OWNED_RESERVATION_PASS cases="<<cases<<" cells="<<cells<<" contention=64 failures="<<cases<<'\n';
}
