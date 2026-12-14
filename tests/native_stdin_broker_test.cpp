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
int main(){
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
    assert(bad.complete_chunk(w.ticket,"\xff\n")==C::Accepted);assert(bad.drive().action==A::Published);assert(bad.poll(k).status==S::InvalidRecord);
    std::cout<<"PASS 5 split/cancel histories; tail replay, stale/cross tickets, EOF, revocation, quota and UTF-8\n";
}
