#include "ActorIoExecutionV1.hpp"
#include <atomic>
#include <iostream>
#include <optional>
#include <thread>
#include <string>
using namespace atto::host;
void check(bool b){if(!b)throw std::logic_error("budget invariant");}
template<class F>void deny(F f){try{f();}catch(const std::logic_error& e){check(std::string(e.what())=="byte full");return;}throw std::logic_error("expected byte denial");}
int main(){
    using L=ActorRetirementLedgerV1;using W=ActorIoExecutionV1;
    for(auto cap:{std::size_t(0),std::size_t(7),std::numeric_limits<std::size_t>::max()}){
        L l(4,cap);auto h=l.begin_handler(),a=l.launch_io(h,cap/2),b=l.launch_io(h,cap-cap/2);
        check(l.io_budget().used==cap&&l.io_budget().free==0);deny([&]{l.launch_io(h,1);});
        check(l.request_cancel(a));l.complete_io(a);l.start_callback(a);check(l.io_budget().used==cap);l.finish_handler(a);
        check(l.io_budget().used==cap-cap/2);l.complete_io(b);l.start_callback(b);l.finish_handler(b);l.finish_handler(h);l.close();check(l.try_retire()&&l.io_budget().used==0);
    }
    for(unsigned i=0;i<256;++i){
        L l(4,8);auto h=l.begin_handler();std::atomic<bool> go{false};std::atomic<unsigned> wins{0},denials{0};
        std::optional<L::Ticket> a,b;
        auto compete=[&](auto& out){while(!go.load())std::this_thread::yield();try{out=l.launch_io(h,8);++wins;}catch(const std::logic_error& e){check(std::string(e.what())=="byte full");++denials;}};
        std::thread x([&]{compete(a);}),y([&]{compete(b);});go=true;x.join();y.join();check(wins==1&&denials==1&&l.io_budget().used==8);
        auto t=a?*a:*b;deny([&]{W w(l,h,W::AllocateBuffer{},std::numeric_limits<std::size_t>::max());});
        l.request_cancel(t);l.complete_io(t);l.start_callback(t);check(l.io_budget().used==8);l.finish_handler(t);
        W worker(l,h,W::AllocateBuffer{},8);check(l.io_budget().used==8);auto done=worker.fail_submission(std::make_exception_ptr(std::runtime_error("rejected")));
        check(done.buffer.size()==8&&l.io_budget().used==8);l.start_callback(done.ticket);l.finish_handler(done.ticket);l.finish_handler(h);l.close();check(l.try_retire()&&l.io_budget().used==0);
    }
    // Impossible allocation must fail without consuming credit or an obligation slot.
    { L l(2,std::numeric_limits<std::size_t>::max());auto h=l.begin_handler();bool failed=false;try{W w(l,h,W::AllocateBuffer{},std::numeric_limits<std::size_t>::max());}catch(const std::length_error&){failed=true;}check(failed&&l.stats().io==0&&l.io_budget().used==0); }
    std::cout<<"NATIVE_BUDGET_PASS|races=256|rejection_cycles=256\n";
}
