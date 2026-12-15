#include "oreslang/runtime/NativeBufferedStdio.hpp"
#include <cassert>
#include <iostream>
using Q=oreslang::runtime::NativeBufferedStdio;
using R=Q::Result;
int main(){
    Q::Owner a{1,1},b{1,2};
    Q q(4,4,4,8);
    assert(q.admit(a,"123").result==R::Accepted);
    auto first=q.take_sink();assert(first && first->payload=="123");
    auto head=q.admit(a,"XX"),tail=q.admit(b,"Y");
    assert(head.result==R::Pending && tail.result==R::Pending);
    assert(q.take_ready(b,tail.ticket)==R::Pending);
    assert(!q.cancel(b,head.ticket) && q.cancel(a,head.ticket));
    assert(q.take_ready(a,tail.ticket)==R::Stale);
    assert(q.take_ready(b,tail.ticket)==R::Accepted);
    assert(q.take_ready(b,tail.ticket)==R::Stale && !q.cancel(b,tail.ticket));
    assert(q.accepted_bytes()==4 && q.finish_sink(first->ticket,true)==R::Accepted);
    auto last=q.take_sink();assert(last && last->payload=="Y");
    assert(q.finish_sink(last->ticket,true)==R::Accepted && q.drained());
    std::cout<<"PASS: FIFO, cancellation, byte cap and generation\n";
    Q x(1,4,1,4),y(1,4,1,4);
    assert(x.admit(a,"1234").result==R::Accepted && y.admit(a,"1234").result==R::Accepted);
    auto tx=x.admit(a,"a"),ty=y.admit(a,"b");
    assert(tx.result==R::Pending && ty.result==R::Pending);
    assert(!y.cancel(a,tx.ticket) && y.take_ready(a,tx.ticket)==R::Stale);
    auto sx=x.take_sink(),sy=y.take_sink();assert(sx && sy);
    assert(y.finish_sink(sx->ticket,true)==R::Stale && y.finish_sink(sy->ticket,true)==R::Accepted);
    assert(y.admit(b,"z").result==R::Quota);
    y.retire(a);assert(y.take_ready(a,ty.ticket)==R::Stale);
    auto next=y.admit(b,"z");assert(next.result==R::Pending);
    y.retire(a);assert(y.take_ready(b,next.ticket)==R::Pending);
    sy=y.take_sink();assert(sy && y.finish_sink(sy->ticket,true)==R::Accepted);
    assert(y.take_ready(b,next.ticket)==R::Accepted);
    x.abort();assert(x.take_ready(a,tx.ticket)==R::Failed && x.accepted_bytes()==4 && !x.drained());
    assert(x.finish_sink(sx->ticket,true)==R::Failed && x.drained() && x.accepted_bytes()==0);
    std::cout<<"PASS: descriptor fences, ready quotas, retirement and abort\n";
    Q z(1,4,2,2);
    for(auto bad:{"\xc0\x80","\xed\xa0\x80","\xf4\x90\x80\x80","\xe2\x82","\x80"})
        assert(z.admit(a,bad).result==R::Invalid);
    assert(z.admit(a,"\xf0\x9f\x98\x80x").result==R::Oversize);
    assert(z.admit(a,"").result==R::Accepted);
    auto p=z.admit(a,"yy");assert(p.result==R::Pending);
    assert(z.admit(b,"z").result==R::Quota);
    z.seal();assert(z.take_ready(a,p.ticket)==R::Closed && z.admit(b,"z").result==R::Closed);
    auto empty=z.take_sink();assert(empty && empty->payload.empty());
    assert(z.finish_sink(empty->ticket,true)==R::Accepted && z.drained());
    std::cout<<"PASS: strict UTF-8, empty records, seal and quotas\n";
    Q fast(2,8,1,8);
    assert(fast.try_admit_immediate(a,"")==R::Accepted);
    auto active=fast.take_sink();assert(active && active->payload.empty());
    assert(fast.try_admit_immediate(a,"")==R::Accepted);
    for(int attempt=0;attempt<128;++attempt)
        assert(!fast.try_admit_immediate(b,"B"));
    assert(fast.accepted_records()==2 && fast.pending_records()==0);
    auto pending=fast.admit(b,"B");
    assert(pending.result==R::Pending && pending.ticket.id==active->ticket.id+2);
    assert(!fast.try_admit_immediate(a,"C"));
    assert(fast.finish_sink(active->ticket,true)==R::Accepted);
    assert(fast.take_ready(b,pending.ticket)==R::Accepted);
    auto second=fast.take_sink();assert(second && second->payload.empty());
    assert(fast.finish_sink(second->ticket,true)==R::Accepted);
    auto third=fast.take_sink();assert(third && third->payload=="B");
    assert(fast.finish_sink(third->ticket,true)==R::Accepted && fast.drained());
    assert(fast.try_admit_immediate({0,1},"x")==R::Invalid);
    assert(fast.try_admit_immediate(a,"\xed\xa0\x80")==R::Invalid);
    assert(fast.try_admit_immediate(a,"\xf0\x9f\x98\x80\xf0\x9f\x98\x80x")==R::Oversize);
    assert(fast.try_admit_immediate(a,"\xc3\xa9")==R::Accepted);
    auto held=fast.take_sink();assert(held && held->payload.size()==2);
    fast.abort();
    assert(fast.accepted_bytes()==2 && !fast.drained());
    assert(fast.try_admit_immediate(b,"C")==R::Failed);
    assert(fast.finish_sink(held->ticket,true)==R::Failed && fast.drained());
    assert(fast.accepted_bytes()==0);
    Q closed;
    closed.seal();
    assert(closed.try_admit_immediate(a,"")==R::Closed);
    std::cout<<"PASS: immediate admission, no receipt or ID on pressure, FIFO and physical charge\n";

    // Empty open queue and failed-but-retired queue are not successful drains.
    for(auto payload: {"", "é", "abc"}) for(bool abort: {false,true}) {
        Q drain(1,4,1,4);
        assert(drain.drained() && !drain.shutdown_drain_status());
        assert(drain.admit(a,payload).result==R::Accepted);
        auto held=drain.take_sink();assert(held);
        drain.seal();assert(!drain.shutdown_drain_status() && !drain.drained());
        if(abort){drain.abort();assert(drain.shutdown_drain_status()==R::Failed);}
        assert(!drain.drained());
        assert(drain.finish_sink(held->ticket,true)==(abort?R::Failed:R::Accepted));
        assert(drain.drained() && drain.shutdown_drain_status()==(abort?R::Failed:R::Accepted));
        assert(drain.finish_sink(held->ticket,true)==R::Stale);
    }
    Q emptyDrain;emptyDrain.seal();assert(emptyDrain.shutdown_drain_status()==R::Accepted);
    std::cout<<"PASS: shutdown drain observation is distinct from physical retirement\n";

    // Descriptor independence: a stalled stdout sink must not prevent stderr
    // delivery, and abort must preserve physical charge until retirement.
    Q out(1,8,2,8),err(1,8,2,8);
    assert(out.try_admit_immediate(a,"full")==R::Accepted);
    auto blocked=out.take_sink();assert(blocked && blocked->payload=="full");
    auto keep=out.admit(b,"tail");assert(keep.result==R::Pending);
    assert(err.try_admit_immediate(a,"diag\n")==R::Accepted);
    auto diagnostic=err.take_sink();assert(diagnostic && diagnostic->payload=="diag\n");
    assert(err.finish_sink(blocked->ticket,true)==R::Stale);
    assert(err.finish_sink(diagnostic->ticket,true)==R::Accepted);
    assert(err.drained() && !out.drained() && out.take_ready(b,keep.ticket)==R::Pending);
    out.abort();
    assert(out.take_ready(b,keep.ticket)==R::Failed);
    assert(out.accepted_bytes()==4 && !out.drained());
    assert(err.try_admit_immediate(a,"after\n")==R::Accepted);
    err.seal();
    auto after=err.take_sink();assert(after && after->payload=="after\n");
    assert(err.finish_sink(after->ticket,true)==R::Accepted);
    assert(err.shutdown_drain_status()==R::Accepted);
    assert(out.finish_sink(blocked->ticket,true)==R::Failed);
    assert(out.drained() && out.accepted_bytes()==0 && out.shutdown_drain_status()==R::Failed);
    std::cout<<"PASS: independent diagnostic delivery and physical retirement\n";

    // Differential check against owned admission. Rejected fast attempts
    // are not replayed into the reference, so record IDs expose any hidden
    // allocation of an identity or queue slot on the pressure path.
    const std::array<std::string_view,7> vectors={"","a","é","€","😀","a😀","abcdefgh"};
    std::size_t histories=0,probes=0;
    for(std::size_t cap=1;cap<=8;++cap)for(std::size_t slots=1;slots<=3;++slots)
    for(auto v1:vectors)for(auto v2:vectors)for(auto v3:vectors){
        Q candidate(slots,cap,2,cap),reference(slots,cap,2,cap);
        for(auto v:{v1,v2,v3}){
            auto bytes=candidate.accepted_bytes(),count=candidate.accepted_records();
            auto result=candidate.try_admit_immediate(a,v);
            if(v.size()>cap)assert(result==R::Oversize);
            else if(count<slots && v.size()<=cap-bytes){
                assert(result==R::Accepted && reference.admit(a,v).result==R::Accepted);
            }else assert(!result);
            assert(candidate.accepted_bytes()==reference.accepted_bytes());
            assert(candidate.accepted_records()==reference.accepted_records());
            assert(candidate.pending_records()==0 && candidate.pending_bytes()==0);
            ++probes;
        }
        candidate.seal();reference.seal();
        while(auto lhs=candidate.take_sink()){
            auto rhs=reference.take_sink();
            assert(rhs && lhs->ticket.id==rhs->ticket.id && lhs->payload==rhs->payload);
            assert(candidate.finish_sink(lhs->ticket,true)==R::Accepted);
            assert(reference.finish_sink(rhs->ticket,true)==R::Accepted);
        }
        assert(candidate.shutdown_drain_status()==R::Accepted && reference.shutdown_drain_status()==R::Accepted);
        ++histories;
    }
    assert(histories==8232 && probes==24696);
    std::cout<<"LLVM_STDIO_IMMEDIATE_DIFFERENTIAL_PASS histories="<<histories<<" probes="<<probes<<"\n";

    // Three independent trusted descriptor lanes. Rotate the blocked lane;
    // physical credits and admission tickets must not escape that lane.
    for(unsigned blocked_lane=0;blocked_lane<3;++blocked_lane)for(bool abort:{false,true}){
        Q o(1,4,2,8),e(1,4,2,8),m(1,4,2,8);
        Q* lanes[]={&o,&e,&m};auto& blocked=*lanes[blocked_lane];
        assert(blocked.try_admit_immediate(a,"😀")==R::Accepted);
        auto physical=blocked.take_sink();assert(physical && physical->payload=="😀");
        auto drop=blocked.admit(a,"X"),keep=blocked.admit(b,"é");
        assert(drop.result==R::Pending && keep.result==R::Pending);
        assert(blocked.cancel(a,drop.ticket));
        for(unsigned i=0;i<3;++i)if(i!=blocked_lane){
            auto& peer=*lanes[i];
            assert(peer.take_ready(b,keep.ticket)==R::Stale);
            assert(!peer.cancel(b,keep.ticket));
            assert(peer.try_admit_immediate(a,"peer")==R::Accepted);
            auto item=peer.take_sink();assert(item && item->payload=="peer");
            assert(peer.finish_sink(physical->ticket,true)==R::Stale);
            peer.seal();assert(peer.finish_sink(item->ticket,true)==R::Accepted);
            assert(peer.shutdown_drain_status()==R::Accepted && peer.drained());
        }
        assert(blocked.accepted_bytes()==4 && blocked.pending_bytes()==2);
        if(abort){
            blocked.abort();assert(blocked.take_ready(b,keep.ticket)==R::Failed);
            assert(blocked.accepted_bytes()==4 && !blocked.drained());
            assert(blocked.finish_sink(physical->ticket,true)==R::Failed);
            assert(blocked.shutdown_drain_status()==R::Failed);
        }else{
            assert(blocked.finish_sink(physical->ticket,true)==R::Accepted);
            assert(blocked.take_ready(b,keep.ticket)==R::Accepted);
            blocked.seal();auto tail=blocked.take_sink();assert(tail && tail->payload=="é");
            assert(blocked.finish_sink(tail->ticket,true)==R::Accepted);
            assert(blocked.shutdown_drain_status()==R::Accepted);
        }
        assert(blocked.drained() && blocked.accepted_bytes()==0 && blocked.pending_bytes()==0);
    }
    std::cout<<"LLVM_STDMETA_THREE_LANE_PASS cases=6\n";
}
