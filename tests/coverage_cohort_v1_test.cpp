#include "CoverageCohortV1.hpp"
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <set>
#include <vector>
using namespace atto::coverage_v1;
static void require(bool b){if(!b)std::abort();}
constexpr Digest map{1},session{2};
constexpr auto max=std::numeric_limits<std::uint32_t>::max();
// Independent finite oracle. A digit per actor describes progress through
// the serialized protocol; 0 absent, 1 active, 2 stopping, 3 drained,
// 4 claimed, 5 cleaned, 6 failed, 7 receipt retained.
struct State { std::array<unsigned,3> phase{}; bool frozen=false,published=false; };
struct Action { unsigned op,id; };
static unsigned key(const State& s){return s.phase[0]+8*s.phase[1]+64*s.phase[2]+512*unsigned(s.frozen)+1024*unsigned(s.published);}
static bool oracle(State& s,Action a){
    if(a.op==0){if(s.frozen || a.id<1 || a.id>3 || s.phase[a.id-1] || std::count_if(s.phase.begin(),s.phase.end(),[](auto p){return p!=0;})>=2 || std::any_of(s.phase.begin()+a.id,s.phase.end(),[](auto p){return p!=0;}))return false;s.phase[a.id-1]=1;return true;}
    if(a.op==1){s.frozen=true;return true;}
    if(a.op==9 || a.op==10){if(!s.frozen||(a.op==9&&s.published)||(!s.phase[0]&&!s.phase[1]&&!s.phase[2]))return false;for(auto p:s.phase)if(p&&p!=7)return false;if(a.op==9)s.published=true;return true;}
    if(a.id<1||a.id>3)return false;
    auto& p=s.phase[a.id-1];
    const std::array<unsigned,10> from{0,0,1,2,3,4,4,5,0,0},to{0,0,2,3,4,5,6,7,0,0};
    if(a.op==8 || p!=from[a.op])return false;
    p=to[a.op];return true;
}
static bool apply(Cohort<2,2>& c,Action a){
    const std::uint64_t id=a.id;
    switch(a.op){
    case 0:return c.admit(id);
    case 1:c.freeze();return true;
    case 2:return c.retire(id,Stop::Cancel);
    case 3:return c.writers_drained(id);
    case 4:return c.claim_cleanup(id);
    case 5:return c.finish_cleanup(id,true);
    case 6:return c.finish_cleanup(id,false);
    case 7:return c.submit({id,map,session,Status::Complete,{1,2}});
    case 8:return c.submit({id,map,session,Status::Pending,{0,0}});
    default:{std::array<std::uint32_t,2> out{71,83};auto status=a.op==9?c.publish(out):c.snapshot(out);if(!status)require(out==std::array<std::uint32_t,2>{71,83});return status.has_value();}
    }
}
struct Node{State state;std::vector<Action> path;};
int main(){
    std::vector<Node> queue{{{}, {}}};std::set<unsigned> seen{0};std::size_t transitions=0;
    for(std::size_t i=0;i<queue.size();++i){
        auto cur=queue[i];
        for(unsigned op=0;op<11;++op)for(unsigned id=0;id<4;++id){
            Action a{op,id};State next=cur.state;const bool want=oracle(next,a);
            Cohort<2,2> actual(map,session);for(auto step:cur.path)require(apply(actual,step));
            require(apply(actual,a)==want);++transitions;
            // Independent value oracle, including after failed operations and publication.
            std::array<std::uint32_t,2> out{71,83};
            const auto n=static_cast<std::uint32_t>(std::count(next.phase.begin(),next.phase.end(),7u));
            const bool ready=next.frozen&&n>0&&std::all_of(next.phase.begin(),next.phase.end(),[](auto p){return p==0||p==7;});
            require(actual.snapshot(out)==(ready?std::optional<Status>{Status::Complete}:std::nullopt));
            require(out==(ready?std::array<std::uint32_t,2>{n,2*n}:std::array<std::uint32_t,2>{71,83}));
            if(want&&seen.insert(key(next)).second){auto path=cur.path;path.push_back(a);queue.push_back({next,path});}
        }
    }
    for(auto reason:{Stop::Normal,Stop::Cancel,Stop::Panic}){
        Cohort<2,2> c(map,session);require(c.admit(1));require(c.admit(2));c.freeze();
        for(std::uint64_t id:{1u,2u}){require(c.retire(id,reason));require(c.writers_drained(id));require(c.claim_cleanup(id));require(c.finish_cleanup(id,true));}
        require(!c.submit({1,map,Digest{9},Status::Complete,{1,0}}));
        require(!c.submit({1,Digest{9},session,Status::Complete,{1,0}}));
        require(!c.submit({1,map,session,Status::Complete,{max,0}}));
        require(!c.submit({1,map,session,Status::Saturated,{1,0}}));
        require(c.submit({1,map,session,Status::Complete,{max-1,3}}));
        require(!c.submit({1,map,session,Status::Complete,{max-1,3}}));
        std::array<std::uint32_t,2> out{71,83};require(!c.publish(out));require(out==std::array<std::uint32_t,2>{71,83});
        require(c.submit({2,map,session,Status::Complete,{1,4}}));
        require(c.snapshot(out)==Status::Saturated);require(out==std::array<std::uint32_t,2>{max,7});
        require(c.publish(out)==Status::Saturated);require(out==std::array<std::uint32_t,2>{max,7});
        out={71,83};require(!c.publish(out));require(out==std::array<std::uint32_t,2>{71,83});
        require(c.snapshot(out)==Status::Saturated);require(out==std::array<std::uint32_t,2>{max,7});
    }
    std::cout<<seen.size()<<" states; "<<transitions<<" transition decisions; 3 terminal-path saturation/identity controls\n";
}
