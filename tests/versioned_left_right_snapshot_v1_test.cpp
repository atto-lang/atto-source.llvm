#include "VersionedLeftRightSnapshotV1.h"
#include <cassert>
#include <iostream>
#include <thread>

int main() {
    using S = oreslang::VersionedLeftRightSnapshotV1<std::uint64_t,2>;
    S s(0);
    auto old=s.try_read(0); assert(old && old->revision==0 && old->value==0);
    assert(s.try_publish_if(0,1)==S::Publish::published);
    assert(s.try_publish_if(1,2)==S::Publish::repair_pending);
    assert(s.try_publish_if(0,99)==S::Publish::stale);
    assert(s.try_step()==S::Step::repaired);
    assert(s.try_publish_if(1,0)==S::Publish::published);
    assert(s.try_step()==S::Step::repaired);
    assert(s.try_publish_if(old->revision,99)==S::Publish::stale);
    auto current=s.try_read(0); assert(current && current->revision==2 && current->value==0);
    assert(!s.try_read(2));
    constexpr auto max=std::numeric_limits<std::uint64_t>::max();
    S e(7,max-1);
    assert(e.try_publish_if(max-1,8)==S::Publish::published);
    assert(e.try_step()==S::Step::repaired);
    assert(e.try_publish_if(max,9)==S::Publish::exhausted);
    auto end=e.try_read(0); assert(end && end->revision==max && end->value==8);
    S counter(0);
    constexpr unsigned rounds=10000;
    auto worker=[&](unsigned slot) {
        for(unsigned i=0;i<rounds;++i) {
            for(;;) {
                auto snap=counter.try_read(slot); assert(snap);
                assert(snap->value==snap->revision);
                auto result=counter.try_publish_if(snap->revision,snap->value+1);
                if(result==S::Publish::published) break;
                assert(result!=S::Publish::exhausted);
                counter.try_step(); std::this_thread::yield();
            }
            counter.try_step();
        }
    };
    std::thread a(worker,0),b(worker,1); a.join();b.join();
    counter.try_step();
    auto final=counter.try_read(0);
    assert(final && final->value==2*rounds && final->revision==2*rounds);
    std::cout<<"PASS: stale and ABA rejection, repair barrier, exhaustion, 20000 competing increments\n";
}
