#include "oreslang/runtime/ProtocolMailboxV1.hpp"
#include <array>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>
using namespace oreslang::runtime;
using Box=ProtocolMailboxV1;
using A=Box::Admission;
using D=Box::Dispatch;
using C=Box::Cancellation;
static void check(bool v) { if(!v) throw std::runtime_error("protocol mailbox invariant"); }
static auto graph() {
    return std::vector<Box::Ledger::Rule>{{"start","go","done",typeid(int)}};
}
int main() {
    const std::array<std::uint8_t,2> data{7,9};
    unsigned cases=0;
    for(unsigned i=0;i<64;++i) {
        Box b(1,1,2,"start","done",3,100,graph());
        auto a=b.open(), c=b.open();
        check(a && c);
        auto first=b.submit(a,"go",data);
        check(first.status==A::admitted && first.pending);
        check(b.submit(a,"go",data).status==A::invalid);
        auto denied=b.submit(c,"go",{});
        check(denied.status==A::not_admitted && !denied.pending);
        check(!b.abort(c));
        auto done=b.dispatch_one([&](auto msg) {
            check(msg.size()==2 && msg[0]==7 && msg[1]==9);
            check(b.outstanding_deliveries()==1);
            check(b.dispatch_one([](auto){return std::type_index(typeid(int));}).status==D::busy);
            auto another=b.open();check(bool(another));
            check(b.submit(another,"go",{}).status==A::not_admitted);
            return std::type_index(typeid(int));
        });
        check(done.status==D::delivered && done.successor && done.successor->state()=="done");
        check(b.complete(done.successor) && !b.complete(done.successor));
        check(b.cancel(first.pending)==C::rejected && b.outstanding_deliveries()==0);
        auto h=b.open();auto q=b.submit(h,"go",{});
        check(q.status==A::admitted && b.cancel(q.pending)==C::outcome_unknown);
        check(b.cancel(q.pending)==C::rejected);
        unsigned calls=0;
        check(b.dispatch_one([&](auto){++calls;return std::type_index(typeid(int));}).status==D::cancelled);
        check(calls==0 && b.outstanding_deliveries()==0);
        auto r=b.submit(b.open(),"go",data);
        check(r.status==A::admitted);
        auto wrong=b.dispatch_one([](auto){return std::type_index(typeid(double));});
        check(wrong.status==D::reply_rejected && !wrong.successor && b.cancel(r.pending)==C::rejected);
        auto f=b.submit(b.open(),"go",data);
        check(f.status==A::admitted);
        bool fault=false;
        try { (void)b.dispatch_one([](auto)->std::type_index{throw std::runtime_error("handler fault");}); }
        catch(const std::runtime_error& e){fault=std::string(e.what())=="handler fault";}
        check(fault && b.outstanding_deliveries()==0 && b.cancel(f.pending)==C::rejected);
        auto unused=b.open();check(bool(unused));
        b.stop();b.stop();
        check(!b.abort(unused) && !b.complete(unused));
        check(b.ready_for_physical_retirement() && !b.open());
        check(b.dispatch_one([](auto){return std::type_index(typeid(int));}).status==D::closed);
        ++cases;
    }
    for(unsigned mode=0;mode<2;++mode) for(unsigned i=0;i<64;++i) {
        Box b(2,2,4,"start","done",4,100,graph());
        Box foreign(2,2,4,"start","done",4,100,graph());
        auto a=b.submit(b.open(),"go",data), q=b.submit(b.open(),"go",data);
        auto x=foreign.submit(foreign.open(),"go",data);
        check(a.status==A::admitted && q.status==A::admitted && x.status==A::admitted);
        check(b.cancel(x.pending)==C::rejected);
        std::promise<void> entered, release;
        auto ready=entered.get_future(), go=release.get_future();
        Box::Outcome result{D::idle,{}};
        std::thread worker([&]{
            result=b.dispatch_one([&](auto msg){
                check(msg.size()==2 && msg[1]==9);
                entered.set_value();go.wait();
                check(msg[0]==7 && msg[1]==9);
                return std::type_index(typeid(int));
            });
        });
        ready.wait();
        check(b.outstanding_deliveries()==1);
        check(b.dispatch_one([](auto){return std::type_index(typeid(int));}).status==D::busy);
        if(mode==0) {
            check(b.cancel(a.pending)==C::outcome_unknown);
            check(b.cancel(a.pending)==C::rejected);
            check(b.submit(b.open(),"go",{}).status==A::not_admitted);
        }
        b.stop();
        check(!b.ready_for_physical_retirement() && b.outstanding_deliveries()==1);
        check(b.cancel(q.pending)==C::rejected);
        release.set_value();worker.join();
        check(result.status==D::cancelled && !result.successor);
        check(b.ready_for_physical_retirement() && b.outstanding_deliveries()==0);
        foreign.stop();check(foreign.ready_for_physical_retirement());
        ++cases;
    }
    // Native port uses positive byte charge even for empty DATA.
    {
        Box b(3,2,1,"start","done",3,100,graph());
        auto a=b.submit(b.open(),"go",{});
        check(a.status==A::admitted);
        check(b.submit(b.open(),"go",{}).status==A::not_admitted);
        auto done=b.dispatch_one([](auto msg){check(msg.empty());return std::type_index(typeid(int));});
        check(done.status==D::delivered);
        b.stop();check(!b.complete(done.successor) && b.ready_for_physical_retirement());
    }
    check(cases==192);
    std::cout<<"PASS LLVM protocol mailbox composition cases=193 HOST_ONLY\n";
}
