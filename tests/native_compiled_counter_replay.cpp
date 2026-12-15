#include "oreslang/runtime/SourceActorBootstrap.h"
#include <chrono>
#include <thread>
#include "oreslang/runtime/TrustedActorScopedAdtMailboxV1.hpp"
#include <array>
#include <iostream>
#include <stdexcept>
extern "C" {
void oreslang_actor_Counter_init(OresActorI64Heap*,uint64_t,uint64_t);
int64_t oreslang_actor_Counter_on_message(OresActorI64Heap*,uint64_t,uint64_t,int64_t);
}
using namespace oreslang::runtime;
using Box=TrustedActorScopedAdtMailboxV1;
using Id=Box::Id;
using Value=Box::Value;
static void require(bool ok){if(!ok)throw std::runtime_error("compiled replay invariant");}
struct Decision {
    std::vector<Id> enabled;
    Id selected;
    int64_t observed;
    bool operator==(const Decision& o)const{return enabled==o.enabled&&selected==o.selected&&observed==o.observed;}
};
using Trace=std::vector<Decision>;
static const Id A{1,1,1,2,1},B{1,1,2,2,1},C{1,1,3,3,1};
static Trace execute(const std::vector<Id>& choices,const Trace* replay=nullptr) {
    auto pool=std::make_shared<TrustedActorBufferPool>(1,4096,32);
    const TrustedBufferActor scopes[2]={{2,1},{3,1}};
    Box left(pool,scopes[0],2,3),right(pool,scopes[1],2,3);
    Box* boxes[2]={&left,&right};
    left.send(A,Box::Box::Wire::SomeOk{1});
    left.send(B,Box::Box::Wire::SomeOk{1});
    right.send(C,Box::Box::Wire::SomeOk{7});
    // Use real bootstrap workers and authenticated logical-frame ABI.
    // Stable logical replay keys are deliberately separate from minted IDs.
    struct Owner {
        OresSourceActorId id;
        ~Owner(){if(id)oreslang_source_actor_stop_id(id);}
    };
    Owner actors[2]={{oreslang_source_actor_spawn_id(oreslang_actor_Counter_init,oreslang_actor_Counter_on_message,1)},
        {oreslang_source_actor_spawn_id(oreslang_actor_Counter_init,oreslang_actor_Counter_on_message,1)}};
    require(actors[0].id&&actors[1].id&&actors[0].id!=actors[1].id);
    for(const auto& a:actors)require(oreslang_source_actor_wait_ready_blocking_id(a.id)==ORES_SOURCE_ACTOR_STARTUP_READY);
    uint64_t processed[2]={0,0};
    Trace trace;
    if(choices.size()!=3)throw std::logic_error("incomplete trace");
    for(auto selected:choices){
        std::vector<Id> enabled;
        std::array<Box::Head,2> heads={left.replay_head(scopes[0]),right.replay_head(scopes[1])};
        for(const auto& head:heads)if(auto m=std::get_if<Box::Message>(&head))enabled.push_back(m->id);
        std::sort(enabled.begin(),enabled.end());
        if(std::find(enabled.begin(),enabled.end(),selected)==enabled.end())throw std::logic_error("choice");
        if(replay&&(trace.size()>=replay->size()||(*replay)[trace.size()].enabled!=enabled||
                !((*replay)[trace.size()].selected==selected)))throw std::logic_error("decision divergence");
        const size_t i=selected.receiver==2?0:1;
        auto result=boxes[i]->replay_poll(scopes[i],heads[i]);
        require(result.has_value());
        const auto& value=std::get<Value>(*result);
        const auto payload=std::get<Box::Box::Wire::SomeOk>(value).value;
        require(oreslang_source_actor_try_send_id(actors[i].id,payload)==1);
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        OresSourceActorMessageReceipt receipt{};
        ++processed[i];
        for(;;){
            require(oreslang_source_actor_message_receipt_id(actors[i].id,&receipt)==1);
            if(receipt.processed_callbacks>=processed[i])break;
            if(std::chrono::steady_clock::now()>=deadline)throw std::runtime_error("guest completion timeout");
            std::this_thread::yield();
        }
        require(receipt.processed_callbacks==processed[i]&&receipt.successful_messages==processed[i]&&receipt.failed_messages==0);
        int64_t observed=receipt.last_success_result;
        Decision d{enabled,selected,observed};
        if(replay&&!(d==(*replay)[trace.size()]))throw std::logic_error("observation divergence");
        trace.push_back(d);
    }
    require(left.pending()==0&&right.pending()==0&&pool->used_bytes()==0);
    if(replay&&trace!=*replay)throw std::logic_error("terminal divergence");
    return trace;
}
template<class F>static void deny(F f){try{f();}catch(const std::logic_error&){return;}throw std::runtime_error("expected divergence");}
int main(){
    for(const auto& choices:std::vector<std::vector<Id>>{{A,B,C},{A,C,B},{C,A,B}}){
        auto t=execute(choices);require(t.size()==3);
        for(const auto& d:t)require(d.observed==(d.selected==A?1:d.selected==B?2:7));
        require(execute(choices,&t)==t);
        auto bad=t;bad[0].enabled.pop_back();deny([&]{execute(choices,&bad);});
        bad=t;bad[0].observed=99;deny([&]{execute(choices,&bad);});
        bad=t;bad.push_back(t.back());deny([&]{execute(choices,&bad);});
    }
    deny([&]{execute({B,A,C});});deny([&]{execute({A,B});});
    std::cout<<"LLVM_COMPILED_COUNTER_REPLAY_PASS schedules=3 replays=3 negatives=11\n";
}
