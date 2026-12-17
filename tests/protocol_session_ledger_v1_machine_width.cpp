// Standalone host-only test: seed reachable counter projections before starting workers.
#define ATTO_PROTOCOL_LEDGER_BOUNDARY_TEST
#ifdef ATTO_FORGE_LEDGER
#include "protocol_session_ledger_v1.hpp"
#define ATTO_LEDGER_NAMESPACE oresforge::runtime
#else
#include "ProtocolSessionLedgerV1.hpp"
#define ATTO_LEDGER_NAMESPACE oreslang::runtime
#endif
#include <atomic>
#include <iostream>
#include <limits>
#include <thread>

namespace ATTO_LEDGER_NAMESPACE {
struct ProtocolSessionLedgerBoundaryProbe {
    using L = ProtocolSessionLedgerV1;
    static void check(bool ok) {
        if (!ok) throw std::runtime_error("machine-width ledger invariant");
    }
    static void seed_issuance(L& l, std::uint64_t v) {
        std::lock_guard<std::mutex> lock(l.gate_);
        check(l.slots_.empty() && !l.retired_ && v < l.limit_);
        l.last_session_ = v;
    }
    static void seed_ordinal(L& l, std::uint64_t v) {
        std::lock_guard<std::mutex> lock(l.gate_);
        check(l.slots_.size() == 1 && !l.retired_ && v < l.limit_);
        auto& s = l.slots_.begin()->second;
        check(s.phase == L::Phase::owned);
        s.ordinal = v;
    }
    static void seed_generation(L& l, std::uint64_t v) {
        std::lock_guard<std::mutex> lock(l.gate_);
        check(l.slots_.empty() && !l.retired_ && v > 0 && v < l.limit_);
        l.generation_ = v;
    }
    static void check_issuance(L& l, std::uint64_t expected, bool occupied) {
        std::lock_guard<std::mutex> lock(l.gate_);
        check(l.last_session_ == expected && l.slots_.size() == (occupied ? 1U : 0U));
        if (occupied) check(l.slots_.begin()->first == expected);
    }
    static void check_ordinal(L& l, std::uint64_t expected) {
        std::lock_guard<std::mutex> lock(l.gate_);
        check(l.slots_.size() == 1 && l.slots_.begin()->second.ordinal == expected);
    }
    static void check_retired(L& l, std::uint64_t expected) {
        std::lock_guard<std::mutex> lock(l.gate_);
        check(l.retired_ && l.generation_ == expected && l.slots_.empty());
    }
};
}
using Probe = ATTO_LEDGER_NAMESPACE::ProtocolSessionLedgerBoundaryProbe;
using L = Probe::L;
static void check(bool ok) { Probe::check(ok); }
template <typename A, typename B> static void race(A left, B right) {
    std::atomic<unsigned> ready{0};
    auto gate = [&] { ++ready; while (ready.load() != 2) std::this_thread::yield(); };
    std::thread a([&] { gate(); left(); }), b([&] { gate(); right(); });
    a.join(); b.join();
}
static L ledger(std::uint64_t limit) {
    return L("Start", "End", 1, limit, {{"Start", "Read", "Start", typeid(int)}});
}
static void issuance(std::uint64_t limit) {
    auto l = ledger(limit);
    Probe::seed_issuance(l, limit-1);
    L::H a,b;
    race([&] { a=l.open(); }, [&] { b=l.open(); });
    check(bool(a) != bool(b));
    Probe::check_issuance(l,limit,true);
    auto h=a?a:b;
    check(!l.open() && l.abort(h) && !l.abort(h) && !l.open());
    Probe::check_issuance(l,limit,false);
}
static void ordinal(std::uint64_t limit) {
    auto l=ledger(limit);
    auto h=l.open(); check(bool(h));
    Probe::seed_ordinal(l,limit-1);
    L::P a,b;
    race([&] { a=l.prepare(h,"Read"); }, [&] { b=l.prepare(h,"Read"); });
    check(bool(a)!=bool(b));
    auto p=a?a:b;
    Probe::check_ordinal(l,limit);
    check(l.admit(p) && l.commit(p));
    auto next=l.reply(p,typeid(int)); check(bool(next));
    check(!l.prepare(next,"Wrong") && !l.open());
    check(!l.prepare(next,"Read") && !l.abort(next));
    check(!l.admit(p) && !l.commit(p) && !l.cancel(p) && !l.reply(p,typeid(int)));
    auto fresh=l.open(); check(bool(fresh));
    Probe::check_issuance(l,2,true);
    check(l.abort(fresh));
}
static void generation(std::uint64_t limit) {
    auto l=ledger(limit);
    Probe::seed_generation(l,limit-1);
    auto h=l.open(); check(bool(h));
    auto p=l.prepare(h,"Read"); check(bool(p));
    bool a=false,b=false;
    race([&] { a=l.restart(); }, [&] { b=l.restart(); });
    check(a!=b);
    check(!l.restart() && !l.open() && !l.admit(p) && !l.commit(p) && !l.cancel(p));
    Probe::check_retired(l,limit);
}
int main(int argc,char** argv) {
    const std::string mode=argc==2?argv[1]:"all";
    check(mode=="all" || mode=="issuance" || mode=="ordinal" || mode=="generation");
    const auto max=std::numeric_limits<std::uint64_t>::max();
    unsigned count=0;
    for(auto limit:{max-1,max}) for(int n=0;n<100;++n) {
        if(mode=="all"||mode=="issuance") { issuance(limit); ++count; }
        if(mode=="all"||mode=="ordinal") { ordinal(limit); ++count; }
        if(mode=="all"||mode=="generation") { generation(limit); ++count; }
    }
    check(count==(mode=="all"?600U:200U));
    std::cout<<"PASS native machine-width races="<<count<<" HOST_ONLY\n";
}
