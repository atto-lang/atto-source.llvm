// Standalone host-runtime history test; no guest or timing claim.
#include "oreslang/runtime/NativeSelectableI64Channel.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <thread>
#include <vector>

enum class Op { Write0, Write1, Read, Close };
struct Event { unsigned begin=0, end=0; int status=0; std::int64_t value=0; };
struct State { bool closed=false; std::deque<std::int64_t> pending; };
static void require(bool ok) { if (!ok) std::abort(); }
static Event spec(State& s, Op op, std::size_t capacity) {
    Event e;
    switch (op) {
    case Op::Write0: case Op::Write1:
        if (s.closed) e.status=2;
        else if (s.pending.size()==capacity) e.status=1;
        else { e.status=0; s.pending.push_back(op==Op::Write0?0:1); }
        break;
    case Op::Read:
        if (s.pending.empty()) e.status=s.closed?4:3;
        else { e.status=5; e.value=s.pending.front(); s.pending.pop_front(); }
        break;
    case Op::Close: e.status=s.closed?7:6; s.closed=true; break;
    }
    return e;
}
static bool linearizable(const State& initial, const std::array<Op,3>& ops,
        const std::array<Event,3>& history, const State& final, std::size_t capacity) {
    std::array<unsigned,3> order{0,1,2};
    do {
        bool valid=true;
        for (unsigned i=0;i<3;++i) for (unsigned j=i+1;j<3;++j)
            if (history[order[j]].end<history[order[i]].begin) valid=false;
        if (!valid) continue;
        State state=initial;
        for (unsigned k:order) {
            const auto want=spec(state,ops[k],capacity);
            if (want.status!=history[k].status || want.value!=history[k].value) {valid=false; break;}
        }
        if (valid && state.closed==final.closed && state.pending==final.pending) return true;
    } while(std::next_permutation(order.begin(),order.end()));
    return false;
}
template<std::size_t Capacity>
static unsigned run() {
    using Channel=oreslang::runtime::NativeSelectableI64Channel<Capacity,4>;
    using W=typename Channel::WriteStatus;
    using R=typename Channel::ReadStatus;
    unsigned histories=0;
    for (unsigned seed=0;seed<4;++seed)
    for (unsigned a=0;a<4;++a) for (unsigned b=0;b<4;++b) for (unsigned c=0;c<4;++c)
    for (unsigned rep=0;rep<4;++rep) {
        Channel channel; State initial;
        if (seed==1 || seed==2 || seed==3) {
            const auto n=seed==1?std::size_t{1}:Capacity;
            for (std::size_t k=0;k<n;++k) {
                const auto v=static_cast<std::int64_t>(10+k);
                require(channel.try_write_result(v)==W::Written); initial.pending.push_back(v);
            }
        }
        if(seed==3){ require(channel.close()); initial.closed=true; }
        const std::array<Op,3> ops{static_cast<Op>(a),static_cast<Op>(b),static_cast<Op>(c)};
        std::array<Event,3> history{};
        std::atomic<unsigned> clock{0};
        std::barrier gate(3);
        std::array<std::thread,3> threads;
        for (unsigned i=0;i<3;++i) threads[i]=std::thread([&,i]{
            gate.arrive_and_wait();
            auto& e=history[i]; e.begin=clock.fetch_add(1);
            if ((i+rep)%3==0) std::this_thread::yield();
            switch(ops[i]) {
            case Op::Write0: case Op::Write1: {
                auto w=channel.try_write_result(ops[i]==Op::Write0?0:1);
                e.status=w==W::Written?0:w==W::WouldBlock?1:2; break;
            }
            case Op::Read: {
                auto r=channel.try_read_result();
                e.status=r.status==R::Value?5:r.status==R::WouldBlock?3:4;
                if(r.status==R::Value)e.value=r.value;
                break;
            }
            case Op::Close: e.status=channel.close()?6:7; break;
            }
            e.end=clock.fetch_add(1);
        });
        for(auto& t:threads)t.join();
        State final; final.closed=channel.closed();
        const auto size=channel.size(); require(size<=Capacity);
        channel.close();
        for(std::size_t k=0;k<size;++k) {
            auto r=channel.try_read_result(); require(r.status==R::Value); final.pending.push_back(r.value);
        }
        require(channel.try_read_result().status==R::Eof);
        require(linearizable(initial,ops,history,final,Capacity));
        ++histories;
    }
    return histories;
}
int main() {
    // Oracle negative control: write then close then read with a false EOF.
    const std::array<Op,3> ops{Op::Write0,Op::Close,Op::Read};
    const std::array<Event,3> good{{{0,1,0,0},{2,3,6,0},{4,5,5,0}}};
    State initial, final; final.closed=true;
    require(linearizable(initial,ops,good,final,1));
    auto bad=good; bad[2].status=4;
    require(!linearizable(initial,ops,bad,final,1));
    const auto total=run<1>()+run<2>()+run<3>();
    require(total==3072);
    std::cout<<"NATIVE_FIFO_LINEARIZABILITY_PASS histories="<<total<<" capacities=3 negative_controls=1\n";
}
