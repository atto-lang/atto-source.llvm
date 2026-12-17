#include "src/main/cpp/oreslang/runtime/NativeStdinLease.hpp"
#include <cassert>
#include <iostream>
using Host=oreslang::runtime::NativeStdinLease;
using S=Host::Status;
using K=Host::Kind;
int main(){
    Host q(8);
    auto a=q.claim(K::Stream).token;
    assert(q.claim(K::Read).status==S::ConsumerBusy);
    assert(q.request(a).status==S::Pending);
    assert(q.request(a).status==S::ReadBusy);
    auto [started,p]=q.start();assert(started==S::Ok);
    assert(q.cancel(a));assert(q.accounting().physical);
    auto b=q.claim(K::Read).token;
    assert(q.request(b).status==S::Pending);
    assert(q.start().first==S::Pending);
    assert(q.poll(a).status==S::StaleLease);
    assert(!q.cancel(a));
    assert(q.complete(p,"")==S::Ok);
    auto empty=q.poll(b);assert(empty.status==S::Record&&empty.record.empty());
    assert(q.complete(p,std::nullopt)==S::StalePhysical);
    auto c=q.claim(K::Stream).token;
    assert(q.request(c).status==S::Pending);
    p=q.start().second;
    assert(q.complete(p,"\xc3\xa9")==S::Ok);
    assert(q.poll(c).record=="\xc3\xa9");
    assert(q.request(c).status==S::Pending);
    p=q.start().second;assert(q.complete(p,std::nullopt)==S::Ok);
    assert(q.poll(c).status==S::Eof);
    auto d=q.claim(K::Read).token;assert(q.request(d).status==S::Eof);
    assert(q.start().first==S::Pending);
    for(auto bad: {std::string_view("\xff"),std::string_view("12345"),std::string_view("\xed\xa0\x80")}){
        Host t(4);auto l=t.claim(K::Read).token;assert(t.request(l).status==S::Pending);
        assert(t.complete(t.start().second,bad)==S::Ok);
        assert(t.poll(l).status==S::InvalidRecord);
        l=t.claim(K::Read).token;assert(t.request(l).status==S::InvalidRecord);
    }
    Host u(4),v(4);
    auto l=u.claim(K::Read).token,m=v.claim(K::Read).token;
    assert(u.request(l).status==S::Pending&&v.request(m).status==S::Pending);
    auto up=u.start().second,vp=v.start().second;
    assert(v.complete(up,std::nullopt)==S::StalePhysical);
    assert(v.poll(l).status==S::StaleLease);
    assert(u.cancel(l));assert(u.complete(up,"\xf0\x9f\x98\x80")==S::Ok);
    assert(u.accounting().staged_bytes==4);
    l=u.claim(K::Stream).token;assert(u.request(l).record=="\xf0\x9f\x98\x80");
    assert(u.request(l).status==S::Pending);up=u.start().second;
    u.revoke();assert(!u.quiescent());assert(u.claim(K::Read).status==S::Revoked);
    assert(u.complete(up,"late")==S::Ok&&u.quiescent()&&!u.accounting().staged);
    assert(v.complete(vp,std::nullopt,true)==S::Ok);
    assert(v.poll(m).status==S::SourceFailure);
    m=v.claim(K::Read).token;assert(v.request(m).status==S::SourceFailure);
    std::cout<<"PASS native stdin lease: cancellation, EOF, UTF-8, cross-descriptor, revoke, sticky failure\n";
}
