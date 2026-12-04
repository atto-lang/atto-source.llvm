#include "CoverageActorAggregateV1.hpp"
#include <cstdlib>
#include <iostream>
using namespace oreslang::coverage_v1;
static void require(bool v) { if (!v) std::abort(); }
int main() {
    constexpr auto max = std::numeric_limits<std::uint32_t>::max();
    const Digest map{1}, session{2};
    const std::array<std::uint64_t,3> expected{1,2,3};
    std::array<bool,3> seen{};
    std::array<std::uint32_t,2> out{};
    const std::array<std::uint32_t,4> values{0,1,max-1,max};
    std::size_t cases=0;
    for (unsigned n=0;n<4096;++n) {
        unsigned x=n;
        std::array<ActorSnapshot<2>,3> rows{};
        std::array<std::uint64_t,2> sum{};
        for (std::size_t i=0;i<3;++i) {
            auto a=values[x%4];x/=4;auto b=values[x%4];x/=4;
            rows[i]={i+1,map,session,(a==max||b==max)?SnapshotStatus::Saturated:SnapshotStatus::Complete,{a,b}};
            sum[0]+=a;sum[1]+=b;
        }
        std::array<std::size_t,3> order{0,1,2};
        do {
            std::array<ActorSnapshot<2>,3> perm{rows[order[0]],rows[order[1]],rows[order[2]]};
            auto status=aggregate_actor_snapshots(map,session,expected,perm,seen,out);
            require(status==(sum[0]>=max||sum[1]>=max?SnapshotStatus::Saturated:SnapshotStatus::Complete));
            require(out[0]==std::min<std::uint64_t>(sum[0],max)&&out[1]==std::min<std::uint64_t>(sum[1],max));
            ++cases;
        } while(std::next_permutation(order.begin(),order.end()));
    }
    const std::array<ActorSnapshot<2>,3> good{{{1,map,session,SnapshotStatus::Complete,{1,0}},{2,map,session,SnapshotStatus::Complete,{1,0}},{3,map,session,SnapshotStatus::Complete,{1,0}}}};
    unsigned rejects=0;
    for(unsigned i=0;i<8;++i){
        auto rows=good;auto ids=expected;out={71,83};
        switch(i){case 0: rows[2].incarnation=2;break;case 1: rows[2].incarnation=4;break;case 2: rows[2].map[0]=9;break;case 3: rows[2].session[0]=9;break;case 4: rows[2].status=SnapshotStatus::Pending;break;case 5: rows[2].hits[0]=max;break;case 6: rows[2].status=SnapshotStatus::Saturated;break;case 7: ids[1]=1;break;}
        require(!aggregate_actor_snapshots(map,session,ids,rows,seen,out));require(out==std::array<std::uint32_t,2>{71,83});++rejects;
    }
    std::cout<<cases<<" aggregate cases; "<<rejects<<" invalid receipts rejected without output change\n";
}
