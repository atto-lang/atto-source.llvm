#include "native_stdin_publish.hpp"
#if defined(ATTO_FORGE_PROBE)
#include "native_stdin_lease.hpp"
using Host = atto::forge::NativeStdinLease;
#else
#include "NativeStdinLease.hpp"
using Host = oreslang::runtime::NativeStdinLease;
#endif
#include <cstdlib>
#include <iostream>
using F = atto::io::NativeStdinFramer;
using S = Host::Status;
using K = Host::Kind;
using atto::io::publish_stdin_frame;
static void require(bool ok) { if (!ok) std::abort(); }
static Host::Physical start(Host& h) {
    auto [status,p] = h.start(); require(status==S::Ok); return p;
}
int main() {
    for (int cancel_at=0; cancel_at<3; ++cancel_at) {
        Host h(8); F f(8);
        auto a=h.claim(K::Read).token;
        require(h.request(a).status==S::Pending);
        auto p=start(h);
        require(!publish_stdin_frame(h,p,f));
        require(h.accounting().physical);
        if(cancel_at==0) require(h.cancel(a));
        require(f.feed("\xf0\x9f").status==F::Status::NeedInput);
        if(cancel_at==1) require(h.cancel(a));
        auto step=f.feed("\x98\x80\r\n\nlast\r");
        require(step.status==F::Status::Record&&step.consumed==4);
        if(cancel_at==2) require(h.cancel(a));
        auto b=h.claim(K::Stream).token;
        require(h.request(b).status==S::Pending&&h.start().first==S::Pending);
        require(publish_stdin_frame(h,Host::Physical{},f)==S::StalePhysical);
        require(f.has_record()&&h.accounting().physical);
        require(publish_stdin_frame(h,p,f)==S::Ok&&!f.has_record());
        require(h.poll(a).status==S::StaleLease);
        auto first=h.poll(b);require(first.status==S::Record&&first.record=="\xf0\x9f\x98\x80");
        require(h.request(b).status==S::Pending);auto p2=start(h);
        require(f.feed("\nlast\r").consumed==1);
        require(publish_stdin_frame(h,p,f)==S::StalePhysical&&f.has_record());
        require(publish_stdin_frame(h,p2,f)==S::Ok);
        auto empty=h.poll(b);require(empty.status==S::Record&&empty.record.empty());
        require(h.request(b).status==S::Pending);auto p3=start(h);
        require(f.feed("last\r").status==F::Status::NeedInput&&f.finish()==F::Status::Record);
        require(publish_stdin_frame(h,p3,f)==S::Ok);
        auto last=h.poll(b);require(last.status==S::Record&&last.record=="last\r");
        require(h.request(b).status==S::Pending);auto p4=start(h);
        require(f.finish()==F::Status::Eof&&h.complete(p4,std::nullopt)==S::Ok);
        require(h.poll(b).status==S::Eof);
    }
    { Host h(8); F f(8); auto a=h.claim(K::Read).token;
      require(h.request(a).status==S::Pending);auto p=start(h);
      require(f.feed("\xff\n").status==F::Status::Record);
      require(publish_stdin_frame(h,p,f)==S::Ok&&!f.has_record());
      require(h.poll(a).status==S::InvalidRecord);
      auto b=h.claim(K::Read).token;require(h.request(b).status==S::InvalidRecord); }
    { Host h(8); F f(8);auto a=h.claim(K::Read).token;
      require(h.request(a).status==S::Pending);auto p=start(h);h.revoke();
      require(!h.quiescent()&&f.feed("late\n").status==F::Status::Record);
      require(publish_stdin_frame(h,p,f)==S::Ok&&!f.has_record()&&h.quiescent());
      require(!h.accounting().staged&&h.claim(K::Read).status==S::Revoked); }
    std::cout<<"PASS frame publication: 3 cancellation cuts, stale tickets, empty/final/EOF, invalid UTF-8, revoke\n";
}
