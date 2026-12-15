
#include "oreslang/runtime/NativeStdioOutputs.hpp"
#include <cassert>
#include <iostream>
using H=oreslang::runtime::NativeStdioOutputs;
using E=H::Endpoint;using Q=H::Queue;using R=Q::Result;
int main(){
    Q::Owner a{1,1},b{2,1};
    for(bool dedicated:{false,true}){
        H h(dedicated,1,4,2,8);
        auto& out=h.queue(E::Out);auto& err=h.queue(E::Err);auto& meta=h.queue(E::Meta);
        assert((&err==&meta)==!dedicated);
        assert(meta.try_admit_immediate(a,"😀")==R::Accepted);
        auto active=meta.take_sink();assert(active);
        assert(out.try_admit_immediate(a,"out")==R::Accepted);
        auto tail=err.admit(b,"é");
        assert(tail.result==(dedicated?R::Accepted:R::Pending));
        if(!dedicated){
            assert(!meta.try_admit_immediate(a,"x"));
            assert(err.accepted_bytes()==4 && err.pending_bytes()==2);
            assert(out.take_ready(b,tail.ticket)==R::Stale);
            assert(!out.cancel(b,tail.ticket));
            assert(meta.finish_sink(active->ticket,true)==R::Accepted);
            assert(err.take_ready(b,tail.ticket)==R::Accepted);
        }else{
            meta.abort();
            assert(meta.accepted_bytes()==4 && !meta.drained());
            assert(err.finish_sink(active->ticket,true)==R::Stale);
            assert(meta.finish_sink(active->ticket,true)==R::Failed);
        }
        auto item=err.take_sink();assert(item && item->payload=="é");
        assert(err.finish_sink(item->ticket,true)==R::Accepted);
        auto ordinary=out.take_sink();assert(ordinary && ordinary->payload=="out");
        assert(out.finish_sink(ordinary->ticket,true)==R::Accepted);
        int physical=0;h.each_physical([&](Q&){++physical;});assert(physical==(dedicated?3:2));
        h.seal();assert(out.shutdown_drain_status()==R::Accepted && err.shutdown_drain_status()==R::Accepted);
        assert(meta.shutdown_drain_status()==(dedicated?R::Failed:R::Accepted));
        assert(meta.try_admit_immediate(a,"late")== (dedicated?R::Failed:R::Closed));
    }
    std::cout<<"LLVM_STDMETA_ROUTER_PASS cases=2\n";
}
