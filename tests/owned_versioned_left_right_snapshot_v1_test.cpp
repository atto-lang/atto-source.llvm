#include "OwnedVersionedLeftRightSnapshotV1.h"
#include <array>
#include <cassert>
#include <iostream>
#include <thread>
#include <type_traits>
#include <utility>

int main(){
    using Table=std::array<std::uint64_t,4>;
    using Store=oreslang::OwnedVersionedLeftRightSnapshotV1<Table,2>;
    using P=Store::Publish;using S=Store::Step;
    static_assert(!std::is_copy_constructible_v<Store>);
    static_assert(!std::is_move_constructible_v<Store>);
    static_assert(!std::is_default_constructible_v<Store::Snapshot>);
    const Table initial{0,~std::uint64_t{0},0,~std::uint64_t{0}};
    Store a(initial),b(initial);
    auto t=a.try_read(0);assert(t);
    assert(b.try_publish_if(*t,initial)==P::foreign);
    auto detached=t->value();detached[0]=99;
    assert(t->value()==initial);
    assert(a.try_publish_if(*t,detached)==P::published);
    assert(a.try_publish_if(*t,initial)==P::stale);
    auto f=a.try_read(0);assert(f&&f->value()==detached);
    assert(a.try_publish_if(*f,initial)==P::repair_pending);
    assert(a.try_step()==S::repaired);
    assert(a.try_publish_if(*f,initial)==P::published);
    assert(a.try_step()==S::repaired);
    assert(a.try_publish_if(*t,initial)==P::stale);
    std::optional<Store::Snapshot> retired;
    {Store old(initial);retired=old.try_read(0);}
    Store replacement(initial);assert(replacement.try_publish_if(*retired,initial)==P::foreign);
    auto moved=std::move(*retired);assert(replacement.try_publish_if(moved,initial)==P::foreign);
    assert(replacement.try_publish_if(*retired,initial)==P::foreign);
    Store edge(initial,std::numeric_limits<std::uint64_t>::max()-1);
    assert(edge.try_publish_if(*edge.try_read(0),detached)==P::published);
    assert(edge.try_step()==S::repaired);
    assert(edge.try_publish_if(*edge.try_read(0),initial)==P::exhausted);
    Store counter(initial);
    auto worker=[&](unsigned id){for(unsigned i=0;i<5000;++i){for(;;){
        auto v=counter.try_read(id);assert(v);auto table=v->value();
        assert(table[1]==~table[0]&&table[3]==~table[2]);
        ++table[2*id];table[2*id+1]=~table[2*id];
        auto p=counter.try_publish_if(*v,table);if(p==P::published)break;
        assert(p==P::stale||p==P::repair_pending||p==P::busy);
        counter.try_step();std::this_thread::yield();
    }counter.try_step();}};
    std::thread x(worker,0),y(worker,1);x.join();y.join();counter.try_step();
    auto end=counter.try_read(0);assert(end&&end->revision()==10000);
    const Table expected{5000,~std::uint64_t{5000},5000,~std::uint64_t{5000}};
    assert(end->value()==expected&&!counter.try_read(2));
    std::cout<<"PASS: reusable owned native snapshot API, identity, exhaustion, 10000 updates\n";
}
