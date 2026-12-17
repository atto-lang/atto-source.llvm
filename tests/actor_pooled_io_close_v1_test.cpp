#include "ActorPooledIoV1.hpp"
#include <future>
#include <iostream>
#include <thread>
#include <string>
using namespace atto::host;
void check(bool b){if(!b)throw std::logic_error("pool drain invariant");}
template<class F>void closed(F f){try{f();}catch(const std::logic_error& e){check(std::string(e.what())=="pool closed");return;}throw std::logic_error("expected pool closed");}
int main(){
    for(unsigned i=0;i<256;++i){
        ActorIoBufferPoolV1 p(2,8);ActorRetirementLedgerV1 l(3,16);auto h=l.begin_handler();
        ActorPooledIoV1 w(p,l,h);std::promise<void> entered,release;auto gate=release.get_future();
        auto worker=std::async(std::launch::async,[&]{w.run([&](auto& b){entered.set_value();gate.wait();b[0]=42;});});
        entered.get_future().wait();p.close();p.close();auto s=p.drain_status();check(s.closed&&s.capacity==2&&s.available==1&&s.leased==1&&!s.drained());
        closed([&]{ActorPooledIoV1 denied(p,l,h);});check(l.io_budget().used==8);
        l.close();l.finish_handler(h);check(w.request_cancel()&&!l.try_retire());release.set_value();worker.get();
        check(!p.drain_status().drained()&&!l.try_retire());
        auto error=w.settle([&](auto& b,auto e){check(!e&&b[0]==42&&!p.drain_status().drained()&&!l.try_retire());});
        check(!error&&p.drain_status().drained()&&l.try_retire());
    }
    for(unsigned i=0;i<256;++i){
        ActorIoBufferPoolV1 p(1,8);ActorRetirementLedgerV1 l(2,8);auto h=l.begin_handler();
        std::atomic<bool> go{false},admitted{false},denied{false};
        std::thread a([&]{while(!go.load())std::this_thread::yield();try{ActorPooledIoV1 w(p,l,h);admitted=true;w.run([](auto&){});check(!w.settle([](auto&,auto){}));}catch(const std::logic_error& e){check(std::string(e.what())=="pool closed");denied=true;}});
        std::thread b([&]{while(!go.load())std::this_thread::yield();p.close();});go=true;a.join();b.join();
        check(admitted!=denied&&p.drain_status().drained()&&l.io_budget().used==0);closed([&]{ActorPooledIoV1 w(p,l,h);});
        l.close();l.finish_handler(h);check(l.try_retire());
    }
    std::cout<<"POOL_CLOSE_PASS|active=256|races=256\n";
}
