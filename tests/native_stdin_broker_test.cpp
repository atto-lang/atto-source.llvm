#define ATTO_STDIN_EXHAUSTION_PROBE
#include "native_stdin_broker.hpp"
#ifdef ATTO_FORGE
#include "native_stdin_lease.hpp"
using Host=atto::forge::NativeStdinLease;
#else
#include "NativeStdinLease.hpp"
using Host=oreslang::runtime::NativeStdinLease;
#endif
#include <cassert>
#include <iostream>
using B=atto::io::NativeStdinBroker<Host>;
using A=B::Action; using C=B::Completion; using S=Host::Status;
static void actual_pipe(){
    B broker(8,2); auto old=broker.claim(Host::Kind::Read).token;
    assert(broker.request(old).status==S::Pending);
    auto first=broker.drive(); assert(first.action==A::ReadChunk);
    assert(broker.cancel(old));
    auto active=broker.claim(Host::Kind::Stream).token;
    assert(broker.request(active).status==S::Pending);
    assert(broker.drive().action==A::Idle);
    char data[2];
    auto complete=[&](std::uint64_t ticket){
        std::cin.read(data,sizeof data); auto n=std::cin.gcount();
        assert(!std::cin.bad());
        assert(broker.complete_chunk(ticket,n?std::optional<std::string_view>(std::string_view(data,static_cast<std::size_t>(n))):std::nullopt)==C::Accepted);
    };
    complete(first.ticket);
    const std::string expected[]={"\xf0\x9f\x98\x80","","x\r"};
    std::size_t seen=0;
    for(int i=0;i<32;i++){
        auto d=broker.drive();
        if(d.action==A::ReadChunk){complete(d.ticket);continue;}
        assert(d.action==A::Published);
        auto r=broker.poll(active);
        if(r.status==S::Eof){assert(seen==3);broker.revoke();assert(broker.quiescent());std::cout<<"PASS actual broker OS pipe with cancelled first read\n";return;}
        assert(r.status==S::Record&&seen<3&&r.record==expected[seen++]);
        assert(broker.request(active).status==S::Pending);
    }
    std::abort();
}

static void level_wake(){
    using G=atto::io::NativeStdinReadContinuation<Host>;
    for(bool retire_first:{false,true})for(int outcome:{0,1,2,3}){
        G g(8,8);auto a=g.begin();auto p=g.drive();assert(!g.wake_token());
        if(retire_first){assert(g.retire(a.token)&&!g.wake_token());}
        if(outcome==0){assert(g.complete_chunk(p.ticket,"x\n")==C::Accepted);assert(!g.wake_token());assert(g.drive().action==A::Published);}
        if(outcome==1){assert(g.complete_chunk(p.ticket,std::nullopt)==C::Accepted);assert(!g.wake_token());assert(g.drive().action==A::Published);}
        if(outcome==2){assert(g.complete_chunk(p.ticket,std::nullopt,true)==C::Accepted);}
        if(outcome==3){assert(g.complete_chunk(p.ticket,"\xff\n")==C::Accepted);assert(g.drive().action==A::Published);}
        if(!retire_first){assert(!g.wake_token());assert(g.retire(a.token));}
        assert(g.wake_token()&&g.wake_token()->id==a.token.id);
        assert(g.complete_chunk(p.ticket,"stale")==C::Stale&&g.wake_token()->id==a.token.id);
        auto r=g.dispatch(a.token);assert(r.status==(outcome==0?S::Record:outcome==1?S::Eof:outcome==2?S::SourceFailure:S::InvalidRecord));
        assert(!g.wake_token()&&g.dispatch(a.token).status==S::StaleLease);
    }
    G g(8,8);auto a=g.begin();auto p=g.drive();assert(g.retire(a.token));
    assert(g.complete_chunk(p.ticket,"x\n")==C::Accepted&&g.drive().action==A::Published&&g.wake_token());
    assert(g.abandon(a.token)&&!g.wake_token());auto b=g.begin();assert(b.result.status==S::Record&&b.result.record=="x");
    std::cout<<"PASS level wake token: terminal callbacks, repeated observation, abandonment\n";
}
static void continuation_gate(){
    using G=atto::io::NativeStdinReadContinuation<Host>;
    for(bool retired_first:{false,true}){
        G g(8,8),foreign(8,8);
        auto a=g.begin(),other=foreign.begin();assert(a.result.status==S::Pending);
        auto l=a.token;auto p=g.drive();assert(p.action==A::ReadChunk);
        assert(!g.retire(other.token)&&g.dispatch(other.token).status==S::StaleLease);
        assert(g.begin().result.status==S::ReadBusy);
        if(retired_first){assert(g.retire(l));assert(g.dispatch(l).status==S::Pending);}
        assert(g.complete_chunk(p.ticket,"a\nb\n")==C::Accepted);
        assert(g.drive().action==A::Published);
        if(!retired_first){assert(g.dispatch(l).status==S::Pending);assert(g.retire(l));}
        auto r=g.dispatch(l);assert(r.status==S::Record&&r.record=="a");
        assert(g.dispatch(l).status==S::StaleLease&&!g.retire(l));
        auto b=g.begin();assert(b.result.status==S::Pending&&g.drive().action==A::Published);
        assert(g.retire(b.token));r=g.dispatch(b.token);assert(r.status==S::Record&&r.record=="b");
        auto e=g.begin();auto q=g.drive();assert(q.action==A::ReadChunk&&g.retire(e.token));
        assert(g.complete_chunk(q.ticket,std::nullopt)==C::Accepted&&g.drive().action==A::Published);
        assert(g.dispatch(e.token).status==S::Eof&&g.begin().result.status==S::Eof);
    }
    for(bool published:{false,true}){
        G g(8,8);auto a=g.begin();auto p=g.drive();
        if(published){assert(g.complete_chunk(p.ticket,"x\n")==C::Accepted&&g.drive().action==A::Published);}
        assert(g.abandon(a.token)&&g.dispatch(a.token).status==S::StaleLease);
        assert(g.begin().result.status==S::ReadBusy&&g.retire(a.token));
        auto b=g.begin();
        if(published){assert(b.result.status==S::Record&&b.result.record=="x");}
        else{assert(b.result.status==S::Pending&&g.drive().action==A::Idle);
            assert(g.complete_chunk(p.ticket,"x\n")==C::Accepted&&g.drive().action==A::Published);
            assert(g.retire(b.token));auto r=g.dispatch(b.token);assert(r.status==S::Record&&r.record=="x");}
    }
    for(bool carrier_first:{false,true}){
        G g(8,8);auto a=g.begin();auto p=g.drive();g.revoke();
        assert(!g.quiescent()&&g.dispatch(a.token).status==S::StaleLease);
        if(carrier_first){assert(g.retire(a.token)&&!g.quiescent());}
        assert(g.complete_chunk(p.ticket,"late")==C::Accepted);
        if(!carrier_first){assert(!g.quiescent()&&g.retire(a.token));}
        assert(g.quiescent()&&g.begin().result.status==S::Revoked);
    }
    {G g(8,8);auto a=g.begin();auto p=g.drive();assert(g.retire(a.token));
     assert(g.complete_chunk(p.ticket,std::nullopt,true)==C::Accepted);
     assert(g.dispatch(a.token).status==S::SourceFailure&&g.dispatch(a.token).status==S::StaleLease);
     assert(g.begin().result.status==S::SourceFailure);}
    std::cout<<"PASS continuation gate: both orders, cross/stale token, abandonment, EOF, transport failure, revoke\n";
}

static void physical_identity_exhaustion(){
    using G=atto::io::NativeStdinReadContinuation<Host>;
    G first(8,8),second(8,8);
    B buffered(8,8);
    auto old=buffered.claim(Host::Kind::Read).token;
    assert(buffered.request(old).status==S::Pending);
    auto p=buffered.drive();assert(p.action==A::ReadChunk);
    assert(buffered.complete_chunk(p.ticket,"a\nsecret")==C::Accepted);
    assert(buffered.drive().action==A::Published);
    assert(buffered.poll(old).record=="a"&&buffered.retained_bytes()==6);
    auto l=buffered.claim(Host::Kind::Read).token;
    assert(buffered.request(l).status==S::Pending);
    auto a=first.begin(),b=second.begin();
    assert(a.result.status==S::Pending&&b.result.status==S::Pending);
    assert(first.retire(a.token));
    // Last operation in this standalone process: no reset or wrap.
    Host::exhaust_ids_for_probe();
    assert(first.drive().action==A::Published);
    assert(first.wake_token()&&first.wake_token()->id==a.token.id);
    assert(first.dispatch(a.token).status==S::IdentityExhausted);
    assert(first.dispatch(a.token).status==S::StaleLease);
    assert(first.begin().result.status==S::IdentityExhausted);
    assert(second.drive().action==A::Published&&!second.wake_token());
    assert(second.retire(b.token)&&second.wake_token()->id==b.token.id);
    assert(second.dispatch(b.token).status==S::IdentityExhausted);
    assert(buffered.drive().action==A::Published&&buffered.retained_bytes()==0);
    assert(buffered.ready(l)&&buffered.poll(l).status==S::IdentityExhausted);
    first.revoke();second.revoke();buffered.revoke();
    assert(first.quiescent()&&second.quiescent()&&buffered.quiescent());
    std::cout<<"PASS physical identity exhaustion wakes exact pending read, purges tail, never wraps\n";
}


static void queued_wake_authority(){
    using G=atto::io::NativeStdinReadContinuation<Host>;
    for(int outcome:{0,1,2}){
        G g(8,8);auto a=g.begin();auto p=g.drive();assert(g.retire(a.token));
        if(outcome==0){assert(g.complete_chunk(p.ticket,"x\n")==C::Accepted);assert(g.drive().action==A::Published);}
        if(outcome==1){assert(g.complete_chunk(p.ticket,std::nullopt)==C::Accepted);assert(g.drive().action==A::Published);}
        if(outcome==2)assert(g.complete_chunk(p.ticket,std::nullopt,true)==C::Accepted);
        auto queued=g.wake_token();assert(queued&&queued->id==a.token.id);
        g.revoke();assert(!g.wake_token()&&g.quiescent());
        assert(g.dispatch(*queued).status==S::StaleLease&&!g.retire(*queued));
        assert(g.begin().result.status==S::Revoked);
    }
    G g(8,8);auto a=g.begin();auto p=g.drive();assert(g.retire(a.token));
    assert(g.complete_chunk(p.ticket,"a\nb\n")==C::Accepted&&g.drive().action==A::Published);
    auto queued=g.wake_token();assert(queued);
    assert(g.dispatch(*queued).record=="a");
    auto b=g.begin();assert(b.result.status==S::Pending&&g.drive().action==A::Published&&g.retire(b.token));
    assert(g.dispatch(*queued).status==S::StaleLease&&!g.retire(*queued));
    assert(g.wake_token()&&g.wake_token()->id==b.token.id);
    assert(g.dispatch(b.token).record=="b");g.revoke();assert(g.quiescent());
    std::cout<<"PASS queued wake revocation and successor authority\n";
}



static void stream_demand_cancellation(){
    using G=atto::io::NativeStdinStreamContinuation<Host>;
    // Cancel before transport completion, after staging, and after the wake
    // has been observed. The same stream, not a new lease, owns the replay.
    for(int order:{0,1,2})for(int outcome:{0,1,2,3}){
        G g(8,16),other(8,8);
        auto l=g.open();auto op=g.next(l.token);auto ticket=g.drive();
        auto foreign=other.next(other.open().token);
        assert(!g.abandon(foreign.token)&&!g.abandon({}));
        const auto complete=[&](){
            if(outcome==0)assert(g.complete_chunk(ticket.ticket,"x\ny\n")==C::Accepted);
            if(outcome==1)assert(g.complete_chunk(ticket.ticket,std::nullopt)==C::Accepted);
            if(outcome==2)assert(g.complete_chunk(ticket.ticket,std::nullopt,true)==C::Accepted);
            if(outcome==3)assert(g.complete_chunk(ticket.ticket,"\xff\n")==C::Accepted);
        };
        if(order!=0){complete();if(outcome!=2)assert(g.drive().action==A::Published);}
        if(order==2){assert(g.retire(op.token)&&g.wake_token()==op.token);}
        assert(g.abandon(op.token)&&!g.abandon(op.token)&&!g.wake_token());
        assert(g.dispatch(op.token).status==S::StaleLease);
        if(order!=2){assert(g.next(l.token).result.status==S::ReadBusy);assert(g.retire(op.token));}
        assert(g.open().status==S::ConsumerBusy);
        if(order==0){assert(g.drive().action==A::Idle);complete();}
        auto next=g.next(l.token);
        auto result=next.result;
        if(result.status==S::Pending){
            assert(next.token!=op.token&&g.retire(next.token));
            assert(g.drive().action==A::Published);
            assert(g.wake_token()==next.token&&!g.abandon(op.token));
            result=g.dispatch(next.token);
            assert(!g.abandon(next.token));
        }
        assert(result.status==(outcome==0?S::Record:outcome==1?S::Eof:outcome==2?S::SourceFailure:S::InvalidRecord));
        if(outcome==0){
            assert(result.record=="x");
            auto tail=g.next(l.token);assert(tail.result.status==S::Pending&&g.retire(tail.token));
            assert(g.drive().action==A::Published&&g.dispatch(tail.token).record=="y");
            assert(g.close(l.token));
        }else assert(g.next(l.token).result.status==S::StaleLease);
        assert(g.complete_chunk(ticket.ticket,"bad\n")==C::Stale);
        g.revoke();assert(g.quiescent());
        other.revoke();assert(other.retire(foreign.token)&&other.quiescent());
    }
    // A stream close or context revoke after a canceled demand still waits
    // for the old carrier and outstanding physical transport.
    for(bool revoke:{false,true}){
        G g(8,8);auto l=g.open();auto op=g.next(l.token);auto p=g.drive();
        assert(g.abandon(op.token));
        if(revoke)g.revoke();else assert(g.close(l.token));
        assert(!g.quiescent()&&g.open().status==S::ReadBusy);
        assert(g.retire(op.token));
        assert(g.complete_chunk(p.ticket,"x\n")==C::Accepted);
        if(!revoke){auto n=g.open();auto read=g.next(n.token);assert(read.result.status==S::Pending&&g.retire(read.token));
            assert(g.drive().action==A::Published&&g.dispatch(read.token).record=="x");g.revoke();}
        assert(g.quiescent());
    }
    std::cout<<"PASS per-demand stream cancellation: 12 outcome/order cases and close/revoke fences\n";
}


static void held_stream_selection(){
    using G=atto::io::NativeStdinStreamContinuation<Host>;
    for(int outcome:{0,1,2,3}){
        G g(8,16);auto l=g.open();
        auto a=g.reserve_next(l.token);assert(a.result.status==S::Pending&&a.token.id);
        auto p=g.drive();assert(p.action==A::ReadChunk);
        if(outcome==0)assert(g.complete_chunk(p.ticket,"x\ny\n")==C::Accepted);
        if(outcome==1)assert(g.complete_chunk(p.ticket,std::nullopt)==C::Accepted);
        if(outcome==2)assert(g.complete_chunk(p.ticket,std::nullopt,true)==C::Accepted);
        if(outcome==3)assert(g.complete_chunk(p.ticket,"\xff\n")==C::Accepted);
        if(outcome!=2)assert(g.drive().action==A::Published);
        assert(g.retire(a.token)&&g.wake_token()==a.token&&g.abandon(a.token));
        // Even already staged terminal outcomes must not be consumed at admission.
        auto b=g.reserve_next(l.token);
        assert(b.result.status==S::Pending&&b.token!=a.token&&!g.wake_token());
        assert(g.dispatch(b.token).status==S::Pending&&g.drive().action==A::Idle);
        assert(g.next(l.token).result.status==S::ReadBusy);
        assert(g.reserve_next(l.token).result.status==S::ReadBusy);
        assert(g.retire(b.token)&&g.wake_token()==b.token);
        assert(g.abandon(b.token)&&g.dispatch(b.token).status==S::StaleLease);
        auto c=g.reserve_next(l.token);assert(c.result.status==S::Pending&&c.token!=b.token);
        assert(!g.abandon(a.token)&&!g.retire(b.token)&&g.retire(c.token));
        assert(g.wake_token()==c.token&&g.dispatch(b.token).status==S::StaleLease);
        auto r=g.dispatch(c.token);
        assert(r.status==(outcome==0?S::Record:outcome==1?S::Eof:outcome==2?S::SourceFailure:S::InvalidRecord));
        assert(g.dispatch(c.token).status==S::StaleLease);
        if(outcome==0){assert(r.record=="x");auto d=g.next(l.token);assert(d.result.status==S::Pending);
            assert(g.retire(d.token)&&g.drive().action==A::Published&&g.dispatch(d.token).record=="y");assert(g.close(l.token));}
        else assert(g.reserve_next(l.token).result.status==S::StaleLease);
        g.revoke();assert(g.quiescent());
    }
    std::cout<<"PASS held stream selection: staged record and terminal outcomes remain unconsumed until commit\n";
}


static void held_select_two_descriptor_loser_retirement(){
    using G=atto::io::NativeStdinStreamContinuation<Host>;
    for(int outcome:{0,1,2,3})for(bool retire_first:{false,true}){
        G winner(8,16),loser(8,16);
        auto wl=winner.open(),ll=loser.open();
        auto w=winner.reserve_next(wl.token),old=loser.reserve_next(ll.token);
        assert(w.result.status==S::Pending&&old.result.status==S::Pending);
        auto wp=winner.drive(),lp=loser.drive();
        assert(wp.action==A::ReadChunk&&lp.action==A::ReadChunk);
        assert(loser.complete_chunk(wp.ticket,std::nullopt)==C::Stale);
        assert(winner.dispatch(old.token).status==S::StaleLease);
        assert(winner.retire(w.token));
        assert(winner.complete_chunk(wp.ticket,"winner\n")==C::Accepted&&winner.drive().action==A::Published);
        assert(winner.dispatch(w.token).record=="winner");
        assert(loser.abandon(old.token)&&loser.dispatch(old.token).status==S::StaleLease);
        assert(loser.reserve_next(ll.token).result.status==S::ReadBusy);
        auto complete=[&]{
            if(outcome==0)assert(loser.complete_chunk(lp.ticket,"x\n")==C::Accepted);
            if(outcome==1)assert(loser.complete_chunk(lp.ticket,std::nullopt)==C::Accepted);
            if(outcome==2)assert(loser.complete_chunk(lp.ticket,std::nullopt,true)==C::Accepted);
            if(outcome==3)assert(loser.complete_chunk(lp.ticket,"\xff\n")==C::Accepted);
        };
        if(retire_first)assert(loser.retire(old.token));
        else{complete();assert(loser.drive().action==A::Idle);assert(loser.reserve_next(ll.token).result.status==S::ReadBusy);assert(loser.retire(old.token));}
        auto next=loser.reserve_next(ll.token);assert(next.result.status==S::Pending&&next.token!=old.token);
        if(retire_first){assert(loser.drive().action==A::Idle);complete();}
        assert(!loser.wake_token()&&loser.dispatch(next.token).status==S::Pending);
        assert(!loser.retire(old.token)&&!loser.abandon(old.token));
        if(outcome!=2)assert(loser.drive().action==A::Published);
        assert(loser.retire(next.token)&&loser.wake_token()==next.token);
        auto result=loser.dispatch(next.token);
        assert(result.status==(outcome==0?S::Record:outcome==1?S::Eof:outcome==2?S::SourceFailure:S::InvalidRecord));
        if(outcome==0)assert(result.record=="x");
        assert(loser.dispatch(next.token).status==S::StaleLease);
        assert(loser.complete_chunk(lp.ticket,std::nullopt)==C::Stale);
        winner.revoke();loser.revoke();assert(winner.quiescent()&&loser.quiescent());
    }
    for(bool carrier_first:{false,true}){
        G g(8,8);auto l=g.open();auto op=g.reserve_next(l.token);auto p=g.drive();
        assert(op.result.status==S::Pending&&p.action==A::ReadChunk);
        g.revoke();assert(g.dispatch(op.token).status==S::StaleLease&&!g.quiescent());
        if(carrier_first){assert(g.retire(op.token));assert(!g.quiescent());}
        assert(g.complete_chunk(p.ticket,"late\n")==C::Accepted);
        if(!carrier_first){assert(!g.quiescent());assert(g.retire(op.token));}
        assert(g.quiescent()&&g.open().status==S::Revoked);
    }
    std::cout<<"PASS held select: eight loser outcome/order cases and two revoke retirement orders\n";
}


static void pair_selection_commit(){
    using G=atto::io::NativeStdinStreamContinuation<Host>;
    for(bool reverse:{false,true})for(bool loser_retired:{false,true})for(int outcome:{0,1,2,3}){
        G a(8,16),b(8,16);
        auto al=a.open(),bl=b.open();auto ao=a.reserve_next(al.token),bo=b.reserve_next(bl.token);
        assert(ao.result.status==S::Pending&&bo.result.status==S::Pending);
        auto& w=reverse?b:a;auto& l=reverse?a:b;
        auto wt=reverse?bo.token:ao.token,lt=reverse?ao.token:bo.token;
        auto ll=reverse?al.token:bl.token;
        auto wp=w.drive(),lp=l.drive();
        assert(G::commit_pair(w,wt,l,lt).status==S::Pending);
        assert(w.complete_chunk(wp.ticket,"win\n")==C::Accepted&&w.drive().action==A::Published);
        if(outcome==0)assert(l.complete_chunk(lp.ticket,"lose\n")==C::Accepted);
        if(outcome==1)assert(l.complete_chunk(lp.ticket,std::nullopt)==C::Accepted);
        if(outcome==2)assert(l.complete_chunk(lp.ticket,std::nullopt,true)==C::Accepted);
        if(outcome==3)assert(l.complete_chunk(lp.ticket,"\xff\n")==C::Accepted);
        if(outcome!=2)assert(l.drive().action==A::Published);
        assert(G::commit_pair(w,wt,l,lt).status==S::Pending);
        assert(w.retire(wt));if(loser_retired)assert(l.retire(lt));
        assert(G::commit_pair(w,wt,w,wt).status==S::StaleLease);
        assert(G::commit_pair(w,wt,l,wt).status==S::StaleLease&&w.wake_token()==wt);
        assert(G::commit_pair(w,wt,l,lt).record=="win");
        assert(G::commit_pair(w,wt,l,lt).status==S::StaleLease);
        assert(l.dispatch(lt).status==S::StaleLease);
        if(!loser_retired){assert(l.reserve_next(ll).result.status==S::ReadBusy);assert(l.retire(lt));}
        auto next=l.reserve_next(ll);assert(next.result.status==S::Pending&&next.token!=lt);
        assert(l.retire(next.token)&&l.wake_token()==next.token);
        auto r=l.dispatch(next.token);
        assert(r.status==(outcome==0?S::Record:outcome==1?S::Eof:outcome==2?S::SourceFailure:S::InvalidRecord));
        if(outcome==0)assert(r.record=="lose");
        w.revoke();l.revoke();assert(w.quiescent()&&l.quiescent());
    }
    // An ordinary next is not a select reservation, even while suspended.
    G a(8,8),b(8,8);auto al=a.open(),bl=b.open();auto ao=a.reserve_next(al.token),bo=b.next(bl.token);
    auto p=a.drive();assert(a.complete_chunk(p.ticket,"x\n")==C::Accepted&&a.drive().action==A::Published&&a.retire(ao.token));
    assert(G::commit_pair(a,ao.token,b,bo.token).status==S::StaleLease&&a.wake_token()==ao.token);
    assert(b.abandon(bo.token)&&b.retire(bo.token));
    auto fresh=b.reserve_next(bl.token);
    assert(G::commit_pair(a,ao.token,b,bo.token).status==S::StaleLease&&a.wake_token()==ao.token);
    assert(G::commit_pair(a,ao.token,b,fresh.token).record=="x");
    assert(b.retire(fresh.token));a.revoke();b.revoke();assert(a.quiescent()&&b.quiescent());
    std::cout<<"PASS pair selection commit: 16 histories, exact held tokens, retirement and loser replay\n";
}


static void shared_descriptor_gate(){
    using G=atto::io::NativeStdinStreamContinuation<Host>;
    for(bool retire_first:{false,true}){
        G g(8,16);
        auto a=g.begin_read();assert(a.result.status==S::Pending&&a.token.id);
        assert(g.open().status==S::ReadBusy&&g.begin_read().result.status==S::ReadBusy);
        auto physical=g.drive();assert(physical.action==A::ReadChunk);
        if(retire_first)assert(g.retire(a.token));
        assert(g.abandon(a.token)&&g.dispatch(a.token).status==S::StaleLease);
        if(!retire_first){assert(g.open().status==S::ReadBusy);assert(g.retire(a.token));}
        auto s=g.open();assert(s.status==S::Ok);
        assert(g.begin_read().result.status==S::ConsumerBusy);
        auto b=g.reserve_next(s.token);assert(b.result.status==S::Pending&&b.token!=a.token);
        assert(g.drive().action==A::Idle&&!g.retire(a.token));
        assert(g.complete_chunk(physical.ticket,"a\nb\nc\n")==C::Accepted);
        assert(g.drive().action==A::Published&&g.retire(b.token));
        assert(g.dispatch(b.token).record=="a");
        assert(g.begin_read().result.status==S::ConsumerBusy&&g.close(s.token));
        auto c=g.begin_read();assert(c.result.status==S::Pending&&g.retire(c.token));
        assert(g.drive().action==A::Published&&g.dispatch(c.token).record=="b");
        auto t=g.open();assert(t.status==S::Ok);
        auto d=g.next(t.token);assert(d.result.status==S::Pending&&g.retire(d.token));
        assert(g.drive().action==A::Published&&g.dispatch(d.token).record=="c");
        assert(g.close(t.token));auto e=g.reserve_read();assert(e.result.status==S::Pending&&g.retire(e.token));
        auto q=g.drive();assert(q.action==A::ReadChunk&&g.complete_chunk(q.ticket,std::nullopt)==C::Accepted);
        assert(g.drive().action==A::Published&&g.dispatch(e.token).status==S::Eof);
        auto f=g.begin_read();assert(f.result.status==S::Pending&&g.retire(f.token)&&g.dispatch(f.token).status==S::Eof);
        g.revoke();assert(g.quiescent());
    }
    G a(8,8),b(8,8);auto x=a.reserve_read(),y=b.reserve_read();
    auto ap=a.drive(),bp=b.drive();
    assert(a.complete_chunk(ap.ticket,"x\n")==C::Accepted&&a.drive().action==A::Published&&a.retire(x.token));
    assert(b.complete_chunk(bp.ticket,"y\n")==C::Accepted&&b.drive().action==A::Published);
    assert(G::commit_pair(a,x.token,b,y.token).record=="x");
    assert(b.open().status==S::ReadBusy&&b.retire(y.token));
    auto s=b.open();auto z=b.reserve_next(s.token);
    assert(b.retire(z.token)&&b.dispatch(z.token).record=="y");
    assert(b.close(s.token));a.revoke();b.revoke();assert(a.quiescent()&&b.quiescent());
    std::cout<<"PASS shared descriptor gate: one-shot/stream handoff, physical replay and selection\n";
}


static void multi_selection_commit(){
    using G=atto::io::NativeStdinStreamContinuation<Host>;
    for(unsigned winner=0;winner<3;winner++){
        G a(8,8),b(8,8),c(8,8);G* gates[]={&a,&b,&c};
        auto bl=b.open();auto x=a.reserve_read(),y=b.reserve_next(bl.token),z=c.reserve_read();
        typename G::Arm arms[]={{&a,x.token},{&b,y.token},{&c,z.token}};
        for(unsigned i=0;i<3;i++){
            auto p=gates[i]->drive();assert(p.action==A::ReadChunk);
            assert(gates[i]->complete_chunk(p.ticket,i==0?"a\n":i==1?"b\n":"c\n")==C::Accepted);
            assert(gates[i]->drive().action==A::Published);
        }
        assert(G::commit_many(arms,3,winner).status==S::Pending);
        assert(gates[winner]->retire(arms[winner].op));
        auto invalid=arms[2];arms[2].op={};
        assert(G::commit_many(arms,3,winner).status==S::StaleLease);
        arms[2]=arms[0];assert(G::commit_many(arms,3,winner).status==S::StaleLease);
        arms[2]=invalid;
        assert(G::commit_many(arms,65,winner).status==S::StaleLease);
        assert(G::commit_many(arms,3,3).status==S::StaleLease);
        assert(gates[winner]->wake_token()==arms[winner].op);
        assert(G::commit_many(arms,3,winner).record==std::string(1,char('a'+winner)));
        assert(G::commit_many(arms,3,winner).status==S::StaleLease);
        for(unsigned i=0;i<3;i++)if(i!=winner){
            assert(gates[i]->dispatch(arms[i].op).status==S::StaleLease);
            assert(gates[i]->retire(arms[i].op));
            auto n=i==1?b.reserve_next(bl.token):gates[i]->begin_read();
            assert(n.result.status==S::Pending&&gates[i]->retire(n.token));
            assert(gates[i]->dispatch(n.token).record==std::string(1,char('a'+i)));
        }
        assert(b.close(bl.token));for(auto* g:gates){g->revoke();assert(g->quiescent());}
    }
    std::cout<<"PASS multi selection commit: mixed arms, all winners, preflight and loser replay\n";
}

static void persistent_stream_gate(){
    using G=atto::io::NativeStdinStreamContinuation<Host>;
    G g(8,16),other(8,16);
    auto s=g.open();assert(s.status==S::Ok);auto a=g.next(s.token);assert(a.result.status==S::Pending);
    auto foreign=other.open();auto fo=other.next(foreign.token);assert(!g.retire(fo.token)&&g.dispatch(fo.token).status==S::StaleLease);
    auto p=g.drive();assert(p.action==A::ReadChunk&&g.next(s.token).result.status==S::ReadBusy);
    assert(g.complete_chunk(p.ticket,"a\nb\nc\n")==C::Accepted&&g.drive().action==A::Published);
    assert(!g.wake_token()&&g.retire(a.token)&&g.wake_token()==a.token);
    assert(g.dispatch(a.token).record=="a");
    auto b=g.next(s.token);assert(b.result.status==S::Pending&&b.token!=a.token);
    assert(!g.retire(a.token)&&g.dispatch(a.token).status==S::StaleLease);
    assert(g.retire(b.token)&&g.drive().action==A::Published&&g.wake_token()==b.token);
    assert(g.dispatch(a.token).status==S::StaleLease&&g.dispatch(b.token).record=="b");
    auto c=g.next(s.token);assert(c.result.status==S::Pending&&g.drive().action==A::Published);
    assert(g.close(s.token)&&g.open().status==S::ReadBusy&&g.dispatch(c.token).status==S::StaleLease);
    assert(g.retire(c.token));auto successor=g.open();assert(successor.status==S::Ok);
    assert(!g.close(s.token)&&g.next(s.token).result.status==S::StaleLease);
    auto staged=g.next(successor.token);assert(staged.result.status==S::Record&&staged.result.record=="c");
    auto e=g.next(successor.token);assert(e.result.status==S::Pending&&g.retire(e.token));auto q=g.drive();
    assert(g.complete_chunk(q.ticket,std::nullopt)==C::Accepted&&g.drive().action==A::Published);
    assert(g.dispatch(e.token).status==S::Eof&&g.next(successor.token).result.status==S::StaleLease);
    auto fresh=g.open();assert(g.next(fresh.token).result.status==S::Eof);
    g.revoke();assert(g.quiescent());other.revoke();assert(other.retire(fo.token)&&other.quiescent());
    for(bool first:{false,true}){
        G x(8,8);auto l=x.open();auto op=x.next(l.token);auto t=x.drive();
        x.revoke();assert(!x.quiescent()&&x.dispatch(op.token).status==S::StaleLease);
        if(first){assert(x.retire(op.token)&&!x.quiescent());}
        assert(x.complete_chunk(t.ticket,"late\n")==C::Accepted);
        if(!first){assert(!x.quiescent()&&x.retire(op.token));}
        assert(x.quiescent()&&x.open().status==S::Revoked);
    }
    for(bool first:{false,true}){
        G x(8,8);auto l=x.open();auto op=x.next(l.token);auto t=x.drive();
        if(first)assert(x.retire(op.token));
        assert(x.complete_chunk(t.ticket,std::nullopt,true)==C::Accepted);
        if(!first)assert(x.retire(op.token));
        assert(x.wake_token()==op.token&&x.dispatch(op.token).status==S::SourceFailure);
        assert(x.next(l.token).result.status==S::StaleLease);
        x.revoke();assert(x.quiescent());
    }
    G exhausted(8,8);auto l=exhausted.open();G::exhaust_ops_for_probe();
    assert(exhausted.next(l.token).result.status==S::IdentityExhausted);
    assert(!exhausted.wake_token()&&exhausted.drive().action==A::Idle&&exhausted.close(l.token));
    exhausted.revoke();assert(exhausted.quiescent());
    std::cout<<"PASS persistent stream gate: FIFO, exact demand identity, terminal and dual retirement, exhaustion\n";
}

int main(int argc,char**){
    if(argc>1){actual_pipe();return 0;}
    continuation_gate();
    level_wake();
    queued_wake_authority();
    held_stream_selection();
    held_select_two_descriptor_loser_retirement();
    stream_demand_cancellation();
    pair_selection_commit();
    shared_descriptor_gate();
    multi_selection_commit();
    persistent_stream_gate();
    for(unsigned cut=1;cut<6;++cut){
        B b(8,16); const std::string bytes="\xf0\x9f\x98\x80\r\n\nlast";
        auto a=b.claim(Host::Kind::Stream).token;
        assert(b.request(a).status==S::Pending); auto t=b.drive();assert(t.action==A::ReadChunk);
        assert(b.drive().action==A::Idle);assert(b.cancel(a));
        assert(b.complete_chunk(t.ticket,std::string_view(bytes).substr(0,cut))==C::Accepted);
        assert(b.drive().action==A::Idle);assert(b.retained_bytes()==cut);
        auto s=b.claim(Host::Kind::Stream).token;assert(b.request(s).status==S::Pending);
        auto u=b.drive();assert(u.action==A::ReadChunk&&u.ticket!=t.ticket);
        assert(b.complete_chunk(t.ticket,"bad\n")==C::Stale);
        assert(b.complete_chunk(u.ticket,std::string_view(bytes).substr(cut))==C::Accepted);
        assert(b.drive().action==A::Published);assert(b.poll(a).status==S::StaleLease);
        auto r=b.poll(s);assert(r.status==S::Record&&r.record==bytes.substr(0,4));
        assert(b.request(s).status==S::Pending);assert(b.drive().action==A::Published);
        r=b.poll(s);assert(r.status==S::Record&&r.record.empty());
        assert(b.request(s).status==S::Pending);auto v=b.drive();assert(v.action==A::ReadChunk);
        assert(b.complete_chunk(v.ticket,std::nullopt)==C::Accepted);
        assert(b.drive().action==A::Published);r=b.poll(s);assert(r.status==S::Record&&r.record=="last");
        assert(b.request(s).status==S::Pending);assert(b.drive().action==A::Published);assert(b.poll(s).status==S::Eof);
        b.revoke();assert(b.quiescent()&&b.retained_bytes()==0);
    }
    B x(8,4),y(8,4);auto a=x.claim(Host::Kind::Read).token,b=y.claim(Host::Kind::Read).token;
    x.request(a);y.request(b);auto p=x.drive(),q=y.drive();assert(p.ticket!=q.ticket);
    assert(x.complete_chunk(q.ticket,"x\n")==C::Stale);
    x.revoke();assert(!x.quiescent());assert(x.complete_chunk(p.ticket,"x\n")==C::Accepted);assert(x.quiescent());
    assert(y.complete_chunk(q.ticket,"12345")==C::Accepted);assert(y.poll(b).status==S::SourceFailure);
    y.revoke();assert(y.quiescent());
    B z(8,8);auto l=z.claim(Host::Kind::Read).token;z.request(l);auto c=z.drive();
    assert(z.complete_chunk(c.ticket,"a")==C::Accepted);z.revoke();assert(z.quiescent()&&z.retained_bytes()==0);
    B bad(8,8);auto k=bad.claim(Host::Kind::Read).token;bad.request(k);auto w=bad.drive();
    assert(bad.complete_chunk(w.ticket,"\xff\nsecret")==C::Accepted);assert(bad.drive().action==A::Published);assert(bad.retained_bytes()==0);assert(bad.poll(k).status==S::InvalidRecord);
    auto next=bad.claim(Host::Kind::Read).token;assert(bad.request(next).status==S::InvalidRecord);assert(bad.drive().action==A::Idle);
    std::cout<<"PASS 5 split/cancel histories; tail replay, stale/cross tickets, EOF, revocation, quota and UTF-8\n";
    physical_identity_exhaustion();
}
