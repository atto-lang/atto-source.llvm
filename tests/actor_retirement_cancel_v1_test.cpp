#include "ActorRetirementLedgerV1.hpp"
#include <atomic>
#include <iostream>
#include <thread>
#include <string>
using Ledger=atto::host::ActorRetirementLedgerV1;
void check(bool b){if(!b)throw std::logic_error("cancel invariant");}
template<class F>void deny(F f){try{f();}catch(const std::logic_error& e){check(std::string(e.what())=="obligation");return;}throw std::logic_error("expected denial");}
int main(){
    for(unsigned i=0;i<512;++i){
        Ledger l(2),other(2);auto h=l.begin_handler(),t=l.launch_io(h),foreign=other.begin_handler();
        deny([&]{l.request_cancel(h);});deny([&]{l.request_cancel(foreign);});
        l.close();l.finish_handler(h);std::atomic<bool> go{false};std::atomic<unsigned> wins{0},duplicates{0};
        auto cancel=[&]{while(!go.load())std::this_thread::yield();if(l.request_cancel(t))++wins;else ++duplicates;};
        std::thread a(cancel),b(cancel);go=true;a.join();b.join();
        check(wins==1&&duplicates==1&&l.stats().io==1&&!l.try_retire());
        l.complete_io(t);deny([&]{l.request_cancel(t);});deny([&]{l.complete_io(t);});
        check(l.stats().callbacks==1&&!l.try_retire());l.start_callback(t);check(!l.try_retire());l.finish_handler(t);check(l.try_retire());deny([&]{l.request_cancel(t);});
    }
    for(unsigned i=0;i<512;++i){
        Ledger l(2);auto h=l.begin_handler(),t=l.launch_io(h);l.close();l.finish_handler(h);
        std::atomic<bool> go{false};bool accepted=false,rejected=false;
        std::thread a([&]{while(!go.load())std::this_thread::yield();try{accepted=l.request_cancel(t);}catch(const std::logic_error& e){check(std::string(e.what())=="obligation");rejected=true;}});
        std::thread b([&]{while(!go.load())std::this_thread::yield();l.complete_io(t);});
        std::thread c([&]{while(!go.load())std::this_thread::yield();check(!l.try_retire());});
        go=true;a.join();b.join();c.join();check(accepted!=rejected);check(l.stats().io==0&&l.stats().callbacks==1&&!l.try_retire());
        l.start_callback(t);l.finish_handler(t);check(l.try_retire());
    }
    Ledger l(2);auto h=l.begin_handler(),old=l.launch_io(h);check(l.request_cancel(old));l.complete_io(old);l.start_callback(old);l.finish_handler(old);
    auto next=l.launch_io(h);deny([&]{l.request_cancel(old);});check(l.request_cancel(next));l.complete_io(next);l.start_callback(next);l.finish_handler(next);l.finish_handler(h);l.close();check(l.try_retire());
    std::cout<<"NATIVE_CANCEL_PASS|duplicate_races=512|completion_races=512\n";
}
