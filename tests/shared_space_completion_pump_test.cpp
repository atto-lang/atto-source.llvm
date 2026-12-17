#include "SharedSpaceCompletionPump.hpp"
#include <cstdlib>
#include <iostream>
#include <thread>
using namespace oreslang::runtime;
static void check(bool b){if(!b)std::abort();}
template<class F> static void rejected(F&& f){try{f();check(false);}catch(const std::logic_error&) {}}
struct Fault {};
int main(){
    using Pump=SharedSpaceCompletionPump<2,2>;
    unsigned cases=0;
    for(bool fault:{false,true})for(unsigned i=0;i<1000;++i){
        auto root=SharedSpaceGate::create_root_on_owner();
        SharedSpaceDispatch scheduler(root);scheduler.attach_participant();
        Pump p(root),q(root);
        check(root.participants()==3&&!root.seal());
        rejected([&]{p.retire();}); // empty but still accepting
        auto t=p.reserve(),u=q.reserve();check(t&&u);
        p.seal();q.seal();check(!p.reserve()&&!q.reserve());
        rejected([&]{p.retire();}); // reserved
        scheduler.retire_participant();check(root.participants()==2&&!root.seal());
        std::thread producer([&]{
            check(p.complete(*t,7)&&q.complete(*u,8));
            rejected([&]{p.retire();});rejected([&]{p.run_one([](auto){check(false);});});
        });producer.join();
        rejected([&]{p.retire();}); // ready
        try{
            check(p.run_one([&](auto v){
                check(v==7&&!root.seal());
                rejected([&]{p.retire();});
                rejected([&]{q.run_one([](auto){check(false);});});
                rejected([&]{q.retire();});
                if(fault)throw Fault{};
            })==Pump::Result::ran);check(!fault);
        }catch(const Fault&){check(fault);}
        p.retire();check(root.participants()==1&&!root.seal());
        rejected([&]{p.retire();});rejected([&]{p.run_one([](auto){check(false);});});
        check(!p.complete(*t,9)&&!p.cancel(*t));
        check(q.run_one([](auto v){check(v==8);})==Pump::Result::ran);
        q.retire();check(root.participants()==0&&root.seal()&&root.retired());++cases;
    }
    // Producer reservation racing retirement is settled by pump seal.
    for(unsigned i=0;i<1000;++i){
        auto root=SharedSpaceGate::create_root_on_owner();Pump p(root);
        std::atomic<bool> go{false};std::optional<Pump::Ticket> t;
        std::thread producer([&]{while(!go.load())std::this_thread::yield();t=p.reserve();});
        go.store(true);p.seal();producer.join();
        if(t){rejected([&]{p.retire();});check(p.cancel(*t));}
        p.retire();check(root.seal()&&root.retired());
    }
    auto root=SharedSpaceGate::create_root_on_owner();
    {Pump abandoned(root);auto t=abandoned.reserve();check(t.has_value());}
    check(root.participants()==1&&!root.seal());
    std::cout<<"ENROLLED_PUMP_PASS lifecycle="<<cases<<" reserve_seal_races=1000\n";
}
