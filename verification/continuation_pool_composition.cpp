// Test-only trusted composition adapter; no physical allocator attestation.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include "MultiPoolReservationLedgerV1.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <vector>
using Fence = oreslang::runtime::NativeSelectContinuationFence<1>;
using Pool = atto_multi_pool_v1::Ledger<2,3>;
constexpr auto MAX = std::numeric_limits<std::uint64_t>::max();
constexpr std::array<Pool::Counts,2> COST{{{MAX-1,2},{1,MAX-2}}};
void require(bool ok, const char* what) { if(!ok){std::cerr<<what<<'\n';std::exit(1);} }
struct Model { bool queued=true, running=false, closed=false, held=true, failed=false; };
std::uint64_t histories=0,steps=0,denied=0,refunds=0,quarantines=0;
void run(const std::vector<int>& a,const std::vector<int>& b,const std::vector<int>& order){
    Pool pool({MAX,MAX});
    Fence fences[2];
    auto r0=pool.reserve({COST[0][0],COST[0][1]});
    auto r1=pool.reserve({COST[1][0],COST[1][1]});
    require(r0.has_value()&&r1.has_value(),"initial reserve");
    const Pool::Receipt* receipts[]={&*r0,&*r1};
    auto t0=fences[0].register_continuation(1),t1=fences[1].register_continuation(1);
    Fence::Ticket tickets[]={t0,t1};
    Fence::Execution execution[2];
    Model m[2];
    bool failed[2]={false,false},held[2]={true,true};
    const std::vector<int>* plans[]={&a,&b};
    std::size_t pos[2]={0,0};
    for(int i:order){
        const int op=(*plans[i])[pos[i]++];
        auto& f=fences[i];auto& s=m[i];
        switch(op){
            case 0: require(f.close()==!s.closed,"close");s.closed=true;s.queued=false;break;
            case 1: require(f.retirement_ready()==(s.closed&&!s.running),"ready");break;
            case 2: {
                const bool expect=s.closed&&!s.running&&s.held&&!s.failed;
                const bool actual=f.retirement_ready()&&held[i]&&!failed[i]&&pool.acknowledge_reclaim(*receipts[i]);
                require(actual==expect,"refund gate");
                if(actual){held[i]=false;s.held=false;++refunds;require(!pool.acknowledge_reclaim(*receipts[i]),"refund replay");}
                else ++denied;
                break;
            }
            case 3: execution[i]=f.try_claim(tickets[i]);require(execution[i].valid()==(s.queued&&!s.closed),"claim");s.queued=false;s.running=true;break;
            case 4: require(execution[i].close()==s.running,"release");s.running=false;require(!execution[i].close(),"release replay");break;
            case 5: require(f.retirement_ready()&&held[i],"external failure precondition");failed[i]=true;s.failed=true;++quarantines;break;
            default: require(false,"op");
        }
        Pool::Counts expected{};
        for(int j=0;j<2;j++){
            require(fences[j].pending_tickets()==std::size_t(m[j].queued),"pending");
            require(fences[j].executing()==std::size_t(m[j].running),"execution");
            require(fences[j].retirement_ready()==(m[j].closed&&!m[j].running),"local retirement");
            if(m[j].held)for(std::size_t k=0;k<2;k++)expected[k]+=COST[j][k];
        }
        require(pool.used()==expected,"vector conservation");
        for(std::size_t k=0;k<2;k++){
            Pool::Request probe{};probe[k]=1;
            auto r=pool.reserve(probe);require(r.has_value()==(expected[k]!=MAX),"capacity");
            if(r){require(pool.acknowledge_reclaim(*r),"probe reclaim");require(!pool.acknowledge_reclaim(*r),"probe replay");}
            require(pool.used()==expected,"probe nonmutation");
        }
        ++steps;
    }
    require(pos[0]==a.size()&&pos[1]==b.size(),"complete schedule");++histories;
}
void enumerate(const std::vector<int>& a,const std::vector<int>& b,std::size_t i,std::size_t j,std::vector<int>& order){
    if(i==a.size()&&j==b.size()){run(a,b,order);return;}
    if(i<a.size()){order.push_back(0);enumerate(a,b,i+1,j,order);order.pop_back();}
    if(j<b.size()){order.push_back(1);enumerate(a,b,i,j+1,order);order.pop_back();}
}
int main(){
    const std::vector<std::vector<int>> plans={{0,1,2,2},{3,0,2,4,2,2},{3,0,4,5,2},{3,4,2,0,2},{3,0,2,4,5,2}};
    // Independent combinatorial census: each local plan has fixed outcomes.
    constexpr std::array<std::array<std::uint64_t,3>,5> outcomes{{{1,1,0},{2,1,0},{1,0,1},{1,1,0},{2,0,1}}};
    for(std::size_t i=0;i<plans.size();++i)for(std::size_t j=0;j<plans.size();++j){
        const auto& a=plans[i];const auto& b=plans[j];
        std::uint64_t n=1;
        for(std::size_t k=1;k<=a.size();++k)n=n*(b.size()+k)/k;
        const auto h=histories,s=steps,d=denied,r=refunds,q=quarantines;
        std::vector<int> order;enumerate(a,b,0,0,order);
        require(histories-h==n&&steps-s==n*(a.size()+b.size()),"per-plan schedule census");
        require(denied-d==n*(outcomes[i][0]+outcomes[j][0]),"per-plan denial census");
        require(refunds-r==n*(outcomes[i][1]+outcomes[j][1]),"per-plan refund census");
        require(quarantines-q==n*(outcomes[i][2]+outcomes[j][2]),"per-plan quarantine census");
    }
    require(histories==9814&&steps==108584&&denied==31556&&refunds==10556&&quarantines==9072,"census");
    std::cout<<"NATIVE_POOL_COMPOSITION_PASS histories="<<histories<<" operations="<<steps<<" capacity_probes="<<steps*2<<" denied="<<denied<<" refunds="<<refunds<<" quarantines="<<quarantines<<'\n';
}
