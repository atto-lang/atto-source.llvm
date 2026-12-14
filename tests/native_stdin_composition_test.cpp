#include "native_stdin_framer.hpp"
#ifdef ATTO_FORGE
#include "native_stdin_lease.hpp"
using Lease = atto::forge::NativeStdinLease;
#else
#include "NativeStdinLease.hpp"
using Lease = oreslang::runtime::NativeStdinLease;
#endif
#include <cassert>
#include <iostream>
using Framer = atto::io::NativeStdinFramer;
using S = Lease::Status;
using F = Framer::Status;

int main() {
    const std::string data = "\xf0\x9f\x98\x80\r\n\nlast";
    std::size_t cases = 0;
    // Cancel at every byte boundary before the first complete record.
    for (std::size_t cut = 0; cut < 6; ++cut) {
        for (bool successor_first : {false,true}) {
            Lease lease(8); Framer frame(8);
            auto a = lease.claim(Lease::Kind::Stream).token;
            assert(lease.request(a).status == S::Pending);
            auto [status,p] = lease.start(); assert(status == S::Ok);
            assert(frame.feed(std::string_view(data).substr(0,cut)).status == F::NeedInput);
            assert(lease.cancel(a));
            Lease::Lease b{};
            if (successor_first) {
                b = lease.claim(Lease::Kind::Read).token;
                assert(lease.request(b).status == S::Pending);
                assert(lease.start().first == S::Pending);
            }
            auto tail = std::string_view(data).substr(cut);
            auto step = frame.feed(tail); assert(step.status == F::Record);
            assert(step.consumed == 6-cut); tail.remove_prefix(step.consumed);
            assert(lease.complete(p,frame.record()) == S::Ok);
            assert(frame.acknowledge());
            assert(lease.complete(p,std::nullopt) == S::StalePhysical);
            assert(lease.poll(a).status == S::StaleLease);
            if (!successor_first) {
                assert(lease.accounting().staged_bytes == 4);
                b = lease.claim(Lease::Kind::Read).token;
            }
            auto r = successor_first ? lease.poll(b) : lease.request(b);
            assert(r.status == S::Record && r.record == data.substr(0,4));
            auto s = lease.claim(Lease::Kind::Stream).token;
            assert(lease.request(s).status == S::Pending);
            auto p2 = lease.start().second;
            step = frame.feed(tail); assert(step.status == F::Record && step.consumed == 1);
            tail.remove_prefix(step.consumed);
            assert(lease.complete(p2,frame.record()) == S::Ok && frame.acknowledge());
            r = lease.poll(s); assert(r.status == S::Record && r.record.empty());
            assert(lease.request(s).status == S::Pending);
            auto p3 = lease.start().second;
            assert(frame.feed(tail).status == F::NeedInput && frame.finish() == F::Record);
            assert(lease.complete(p3,frame.record()) == S::Ok && frame.acknowledge());
            r = lease.poll(s); assert(r.status == S::Record && r.record == "last");
            assert(lease.request(s).status == S::Pending);
            auto p4 = lease.start().second; assert(frame.finish() == F::Eof);
            assert(lease.complete(p4,std::nullopt) == S::Ok);
            assert(lease.poll(s).status == S::Eof);
            assert(!lease.accounting().physical && !lease.accounting().staged);
            ++cases;
        }
    }
    // A record arriving after revoke retires the physical ticket but publishes nothing.
    Lease lease(4); Framer frame(4);
    auto a = lease.claim(Lease::Kind::Read).token;
    assert(lease.request(a).status == S::Pending); auto p = lease.start().second;
    assert(frame.feed("a").status == F::NeedInput); lease.revoke();
    assert(!lease.quiescent()); assert(frame.feed("\n").status == F::Record);
    assert(lease.complete(p,frame.record()) == S::Ok && frame.acknowledge());
    assert(lease.quiescent() && !lease.accounting().staged);
    // Strict UTF-8 is checked at lease admission, not by byte framer.
    Lease invalid(4); Framer bad(4); auto t = invalid.claim(Lease::Kind::Read).token;
    assert(invalid.request(t).status == S::Pending); auto ip = invalid.start().second;
    assert(bad.feed("\xff\n").status == F::Record);
    assert(invalid.complete(ip,bad.record()) == S::Ok && bad.acknowledge());
    assert(invalid.poll(t).status == S::InvalidRecord);
    std::cout << "PASS " << cases << " split/cancel histories, revoke and malformed UTF-8\n";
}
