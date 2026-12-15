#include "pending_index.hpp"
#include <cassert>
#include <iostream>

// Successful service decisions only: no wall-clock or concurrency bound.
template<unsigned N> void fairness() {
    for (unsigned cursor=0; cursor<N; ++cursor) {
        for (unsigned target=0; target<N; ++target) {
            PendingIndex<N> p;
            const unsigned previous=(cursor+N-1)%N;
            assert(p.insert(previous)&&p.commit(previous));
            for(unsigned id=0;id<N;++id)assert(p.insert(id));
            const unsigned bound=(target+N-cursor)%N+1;
            for(unsigned service=1;service<=bound;++service) {
                const auto selected=p.candidate();
                assert(selected);
                assert(!p.commit((*selected+1)%N));
                assert(p.candidate()==selected);
                assert(p.commit(*selected)&&p.invariant());
                assert((*selected==target)==(service==bound));
                if(*selected!=target)assert(p.insert(*selected));
            }
        }
    }
    for(unsigned target=0;target<N;++target) {
        PendingIndex<N> p;
        assert(p.insert(target));
        uint32_t seed=0x31415926u^target;
        bool served=false;
        for(unsigned service=0;service<N;++service) {
            for(unsigned i=0;i<N;++i) {
                seed^=seed<<13;seed^=seed>>17;seed^=seed<<5;
                const unsigned id=seed%N;
                if(id!=target) {
                    if((seed&128)==0)p.insert(id);else p.remove(id);
                }
            }
            const auto selected=p.candidate();
            assert(selected&&p.commit(*selected)&&p.invariant());
            if(*selected==target){served=true;break;}
        }
        assert(served);
    }
}
int main() {
    fairness<65>();fairness<128>();fairness<129>();
    std::cout<<"PENDING_FAIRNESS_PASS pairs=37250 churn=322\n";
}
