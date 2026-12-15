#include "pending_index.hpp"
#include <cassert>
#include <iostream>

// One successful publication in every sparse-mask state. Membership may
// change arbitrarily between successful services, except the target stays.
int main() {
    constexpr unsigned N=64;
    constexpr std::array<unsigned,8> ids{60,61,62,63,0,1,2,3};
    unsigned cases=0, selections=0, decreases=0;
    for(unsigned cursor=0;cursor<N;++cursor) {
        for(unsigned t=0;t<ids.size();++t) {
            const unsigned target=ids[t];
            for(unsigned mask=0;mask<(1u<<ids.size());++mask) {
                if(!(mask&(1u<<t)))continue;
                PendingIndex<N> p;
                const unsigned previous=(cursor+N-1)%N;
                assert(p.insert(previous)&&p.commit(previous));
                for(unsigned i=0;i<ids.size();++i)
                    if(mask&(1u<<i))assert(p.insert(ids[i]));
                const unsigned before=(target+N-cursor)%N+1;
                const auto selected=p.candidate();
                assert(selected);
                assert(!p.commit((*selected+1)%N));
                assert(p.candidate()==selected);
                assert(p.commit(*selected)&&p.invariant());
                if(*selected==target)++selections;
                else {
                    const unsigned after=(target+N-((*selected+1)%N))%N+1;
                    assert(after<before);
                    ++decreases;
                    assert(p.insert(*selected)&&p.invariant());
                }
                ++cases;
            }
        }
    }
    assert(cases==65536&&selections+decreases==cases);
    std::cout<<"PENDING_RANK_PASS cases="<<cases<<" selections="<<selections<<" decreases="<<decreases<<'\n';
}
