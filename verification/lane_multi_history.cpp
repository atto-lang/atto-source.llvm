// Host-only observed histories: three actors, two same-domain lanes.
#define ATTO_LANE_QUEUE_LIBRARY_ONLY
#include "lane_lock.cpp"
#include <algorithm>
#include <atomic>
#include <vector>

using T=Queues::Ticket;
enum class Op { transfer, claim, cancel };
struct Call { Op op; unsigned actor, lane; uint64_t gen; unsigned begin=0,end=0; bool ok=false; };
struct Model {
    std::array<std::vector<unsigned>,2> q;
    std::array<unsigned,3> moves{};
    std::array<int,3> running{-1,-1,-1};
};
bool apply(Model& m,const Call& c,uint64_t gen) {
    if(c.gen!=gen)return false;
    unsigned lane=0;
    while(lane<2&&std::find(m.q[lane].begin(),m.q[lane].end(),c.actor)==m.q[lane].end())++lane;
    if(lane==2)return false;
    auto& src=m.q[lane];
    if(c.op==Op::transfer){
        auto& dst=m.q[1-lane];
        if(c.lane!=lane||src.back()!=c.actor||dst.size()==2||m.moves[c.actor]==2)return false;
        src.pop_back();dst.push_back(c.actor);++m.moves[c.actor];return true;
    }
    if(c.op==Op::claim){
        if(c.lane!=lane||src.front()!=c.actor)return false;
        src.erase(src.begin());m.running[c.actor]=static_cast<int>(lane);return true;
    }
    src.erase(std::find(src.begin(),src.end(),c.actor));return true;
}
bool witness(const std::array<Call,4>& calls,const Model& initial,uint64_t gen,
             const std::array<std::vector<unsigned>,2>& drained,const std::array<int,3>& running){
    std::array<unsigned,4> order{0,1,2,3};
    do{
        auto m=initial;bool valid=true;
        for(unsigned i=0;i<4;++i){
            const auto& c=calls[order[i]];
            for(unsigned j=i+1;j<4;++j)if(calls[order[j]].end<c.begin)valid=false;
            if(apply(m,c,gen)!=c.ok)valid=false;
        }
        if(valid&&m.q==drained&&m.running==running)return true;
    }while(std::next_permutation(order.begin(),order.end()));
    return false;
}
int main(){
    Model control;control.q[0]={0,1};control.q[1]={2};
    const std::array<Call,4> invalid{{{Op::transfer,0,0,1,1,2,true},{Op::claim,0,1,1,3,4,true},{Op::cancel,1,0,1,5,6,true},{Op::cancel,2,0,1,7,8,true}}};
    const std::array<std::vector<unsigned>,2> empty{};
    assert(!witness(invalid,control,1,empty,{1,-1,-1})); // non-tail steal
    auto noops=invalid;for(auto& c:noops)c.gen=0,c.ok=false;
    assert(witness(noops,control,1,control.q,{-1,-1,-1}));
    assert(!witness(noops,control,1,empty,{-1,-1,-1})); // lost queue entries
    constexpr unsigned rounds=4000;
    Queues q;std::array<Call,4> calls{};std::atomic<unsigned> clock{0};std::barrier gate(5);
    std::array<std::thread,4> workers;
    for(unsigned w=0;w<4;++w)workers[w]=std::thread([&,w]{
        for(unsigned i=0;i<rounds;++i){
            gate.arrive_and_wait();auto& c=calls[w];const T t{c.actor,c.gen};c.begin=clock.fetch_add(1);
            switch(c.op){case Op::transfer:c.ok=q.transfer(t,c.lane,1-c.lane);break;case Op::claim:c.ok=q.claim(t,c.lane);break;case Op::cancel:c.ok=q.cancel(t);break;}
            c.end=clock.fetch_add(1);gate.arrive_and_wait();
        }
    });
    for(unsigned i=0;i<rounds;++i){
        uint64_t gen=i+1;Model initial;
        unsigned a=i%3,b=(a+1)%3,c=(a+2)%3;
        unsigned home=(i/3)%2;
        initial.q[home]={a,b};initial.q[1-home]={c};
        for(unsigned lane=0;lane<2;++lane)for(auto id:initial.q[lane])assert(q.enqueue(id,lane)==gen);
        calls={{{Op::transfer,i%5==0?a:b,home,gen},{Op::transfer,c,1-home,i%7==0?gen-1:gen},{Op::claim,i%3==0?b:a,home,gen},{Op::cancel,i%2==0?c:b,0,gen}}};
        clock.store(0);gate.arrive_and_wait();gate.arrive_and_wait();
        assert(q.invariant());
        std::array<int,3> running{-1,-1,-1};
        for(unsigned id=0;id<3;++id)for(unsigned lane=0;lane<2;++lane)if(q.finish({id,gen},lane)){assert(running[id]==-1);running[id]=static_cast<int>(lane);}
        std::array<std::vector<unsigned>,2> drained;
        for(unsigned lane=0;lane<2;++lane)for(unsigned round=0;round<3;++round){
            bool found=false;
            for(unsigned id=0;id<3;++id)if(q.claim({id,gen},lane)){
                drained[lane].push_back(id);assert(q.finish({id,gen},lane));found=true;break;
            }
            if(!found)break;
        }
        assert(witness(calls,initial,gen,drained,running));assert(q.invariant());
    }
    for(auto& w:workers)w.join();
    std::cout<<"MULTI_LANE_HISTORY_PASS histories=4000 calls=16000 controls=2\n";
}
