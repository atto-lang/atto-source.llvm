#include "CarrierProbePolicy.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>

// An all-unknown topology has one local tier. Its local and global victim
// orders can therefore be predicted by independent rotated peer lists.
inline void audit_probe_reconfiguration() {
    using namespace oreslang::numa;
    auto require=[](bool ok){if(!ok) std::abort();};
    const std::size_t spans[]={2,3,7,64,512,5,2,511,3,17};
    const std::size_t budgets[]={1,2,63,64,std::numeric_limits<std::size_t>::max()};
    ProbeCursor cursor;
    std::size_t local=0,global=0,phase=0;
    std::uint64_t accepted=0,rejected=0,selections=0;
    for(std::size_t cycle=0;cycle<8;++cycle){
        for(auto n:spans){
            const auto plan=Plan::build(std::vector<Location>(n));
            require(plan.has_value());
            for(std::size_t j=0;j<4*(n-1)+4;++j){
                const auto home=(cycle+j)%n;
                const auto budget=budgets[(cycle+j)%5];
                const auto invalid_count=1+(cycle+j)%4;
                for(std::size_t k=0;k<invalid_count;++k){
                    ProbeCursor::Batch b;
                    switch((cycle+j+k)%4){
                    case 0: b=cursor.next(*plan,home,n,false,budget); break;
                    case 1: b=cursor.next(*plan,home,n,true,0); break;
                    case 2: b=cursor.next(*plan,home,n+1,true,budget); break;
                    default: b=cursor.next(*plan,n,n,true,budget); break;
                    }
                    require(b.count==0 && !b.global); ++rejected;
                }
                std::vector<std::size_t> peers;
                for(std::size_t lane=0;lane<n;++lane) if(lane!=home) peers.push_back(lane);
                const bool is_global=phase==3;
                auto& index=is_global?global:local;
                const auto start=index%peers.size();
                auto expected_count=peers.size();
                if(expected_count>63) expected_count=63;
                if(expected_count>budget) expected_count=budget;
                const auto b=cursor.next(*plan,home,n,true,budget);
                require(b.global==is_global && b.count==expected_count);
                for(std::size_t k=0;k<expected_count;++k){
                    require(b.lanes[k]==peers[(start+k)%peers.size()]); ++selections;
                }
                index=(start+1)%peers.size(); phase=(phase+1)%4; ++accepted;
            }
        }
    }
    require(accepted>30000 && rejected>accepted && rejected<4*accepted && selections>accepted);
    std::cout<<"RECONFIGURATION_PASS accepted="<<accepted<<" rejected="<<rejected<<" selections="<<selections<<'\n';
}

int main(){audit_probe_reconfiguration();}
