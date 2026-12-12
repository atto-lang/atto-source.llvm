#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

// Trusted-host test oracle: not a proof of arbitrary concurrency or guest lowering.
namespace atto_mailbox_history_v1 {
enum class Op { Send, Poll, Close, Abort };
enum class Kind { Ok, Full, Message, Empty, Closed, Discarded };
struct Outcome {
    Kind kind;
    int value = 0;
    bool operator==(const Outcome& o) const { return kind == o.kind && value == o.value; }
};
struct Input { Op op; int value = 0; };
struct Call { int begin = -1, end = -1; Outcome out{Kind::Empty}; };
struct State {
    bool closed = false;
    std::vector<int> queue;
    bool operator==(const State& o) const { return closed == o.closed && queue == o.queue; }
};
struct Scenario { const char* name; State initial; std::array<Input,3> ops; };
inline void require(bool ok, const char* why) { if (!ok) throw std::logic_error(why); }

// Pure sequential specification. No implementation locks, staging, or
// publication timestamps are visible to the oracle.
inline Outcome apply(State& s, Input i) {
    switch (i.op) {
    case Op::Send:
        if (s.closed) return {Kind::Closed};
        if (s.queue.size() >= 2) return {Kind::Full};
        s.queue.push_back(i.value); return {Kind::Ok};
    case Op::Poll:
        if (s.queue.empty()) return {s.closed ? Kind::Closed : Kind::Empty};
        { const auto n = s.queue.front(); s.queue.erase(s.queue.begin()); return {Kind::Message,n}; }
    case Op::Close: s.closed = true; return {Kind::Ok};
    case Op::Abort:
        { const auto n = static_cast<int>(s.queue.size()); s.closed = true; s.queue.clear(); return {Kind::Discarded,n}; }
    }
    throw std::logic_error("unknown operation");
}
inline bool linearizable(const Scenario& sc, const std::array<Call,3>& calls, const State& observed) {
    for (const auto& c : calls) require(c.begin >= 0 && c.end > c.begin, "invalid call interval");
    const std::array<std::array<int,3>,6> orders{{{{0,1,2}},{{0,2,1}},{{1,0,2}},{{1,2,0}},{{2,0,1}},{{2,1,0}}}};
    for (const auto& order : orders) {
        State s = sc.initial;
        bool legal = true;
        for (int i=0;i<3 && legal;++i) {
            for (int j=i+1;j<3;++j)
                if (calls[order[j]].end < calls[order[i]].begin) legal = false;
            if (!(apply(s,sc.ops[order[i]]) == calls[order[i]].out)) legal = false;
        }
        if (legal && s == observed) return true;
    }
    return false;
}
inline void controls() {
    const Scenario duplicate{"duplicate poll",{false,{1}},{{{Op::Poll},{Op::Poll},{Op::Close}}}};
    const std::array<Call,3> duplicate_calls{{{0,3,{Kind::Message,1}},{1,4,{Kind::Message,1}},{2,5,{Kind::Ok}}}};
    require(!linearizable(duplicate,duplicate_calls,{true,{}}),"duplicate poll mutant escaped");
    const Scenario lost{"lost data",{false,{1}},{{{Op::Close},{Op::Poll},{Op::Poll}}}};
    const std::array<Call,3> lost_calls{{{0,1,{Kind::Ok}},{2,3,{Kind::Closed}},{4,5,{Kind::Closed}}}};
    require(!linearizable(lost,lost_calls,{true,{}}),"graceful discard mutant escaped");
    const Scenario late{"late send",{false,{}},{{{Op::Close},{Op::Send,2},{Op::Poll}}}};
    const std::array<Call,3> late_calls{{{0,1,{Kind::Ok}},{2,3,{Kind::Ok}},{4,5,{Kind::Message,2}}}};
    require(!linearizable(late,late_calls,{true,{}}),"post-close admission mutant escaped");
    const std::array<Call,3> valid_calls{{{0,1,{Kind::Ok}},{2,3,{Kind::Closed}},{4,5,{Kind::Closed}}}};
    require(linearizable(late,valid_calls,{true,{}}),"valid control rejected");
}

// Factory constructs a fresh actual mailbox adapter. Adapter::execute(Input)
// returns the normalized operation result; drain_state() observes residual DATA
// after workers join and verifies any implementation-specific credit invariant.
template<class Factory> void run(Factory factory) {
    controls();
    const std::array<Scenario,8> scenarios{{
        {"send-send-poll",{false,{1}},{{{Op::Send,2},{Op::Send,3},{Op::Poll}}}},
        {"send-close-poll",{false,{}},{{{Op::Send,2},{Op::Close},{Op::Poll}}}},
        {"poll-abort-poll",{false,{1,2}},{{{Op::Poll},{Op::Abort},{Op::Poll}}}},
        {"close-abort-send",{false,{1}},{{{Op::Close},{Op::Abort},{Op::Send,2}}}},
        {"poll-poll-close",{false,{1}},{{{Op::Poll},{Op::Poll},{Op::Close}}}},
        {"abort-abort-poll",{false,{1,2}},{{{Op::Abort},{Op::Abort},{Op::Poll}}}},
        {"send-send-close",{false,{}},{{{Op::Send,2},{Op::Send,3},{Op::Close}}}},
        {"send-abort-poll",{false,{1}},{{{Op::Send,2},{Op::Abort},{Op::Poll}}}}
    }};
    unsigned histories=0, forced_overlap=0, serial_controls=0;
    for (const auto& sc:scenarios) for (unsigned iteration=0;iteration<96;++iteration) {
        auto adapter=factory();
        for (int v:sc.initial.queue) require(adapter.execute({Op::Send,v})==Outcome{Kind::Ok},"seed admission failed");
        std::array<Call,3> calls{};
        std::array<std::exception_ptr,3> errors{};
        std::atomic<int> clock{0}, ready{0}, invoked{0}, turn{0};
        const unsigned mode=iteration%3;
        std::array<std::thread,3> workers;
        for(int i=0;i<3;++i) workers[i]=std::thread([&,i]{
            ++ready;
            while(ready.load()!=3) std::this_thread::yield();
            const int position=(i+static_cast<int>(iteration/3))%3;
            if(mode==2) while(turn.load()!=position) std::this_thread::yield();
            for(unsigned k=0;k<(iteration+static_cast<unsigned>(i))%4;++k) std::this_thread::yield();
            calls[i].begin=clock.fetch_add(1);
            if(mode==0){++invoked;while(invoked.load()!=3) std::this_thread::yield();}
            try { calls[i].out=adapter.execute(sc.ops[i]); }
            catch(...) { errors[i]=std::current_exception(); }
            calls[i].end=clock.fetch_add(1);
            if(mode==2) ++turn;
        });
        for(auto& w:workers) w.join();
        for(const auto& error:errors) if(error) std::rethrow_exception(error);
        const State residual=adapter.drain_state();
        if(!linearizable(sc,calls,residual)){
            std::cerr<<"nonlinearizable mailbox history: "<<sc.name<<" iteration="<<iteration<<'\n';
            for(const auto& call:calls) std::cerr<<call.begin<<','<<call.end<<','<<static_cast<int>(call.out.kind)<<','<<call.out.value<<'\n';
            std::cerr<<"residual closed="<<residual.closed<<" data=";
            for(int v:residual.queue) std::cerr<<v<<',';
            std::cerr<<'\n';
            throw std::logic_error("observed history has no legal serialization");
        }
        ++histories;
        if(mode==0) ++forced_overlap;
        if(mode==2) ++serial_controls;
    }
    require(histories==768&&forced_overlap==256&&serial_controls==256,"history coverage");
    std::cout<<"NATIVE_MAILBOX_HISTORY_PASS|histories="<<histories<<"|forced_overlap="<<forced_overlap<<"|serial_controls="<<serial_controls<<"|negative_controls=3|guest=no\n";
}
} // namespace atto_mailbox_history_v1
