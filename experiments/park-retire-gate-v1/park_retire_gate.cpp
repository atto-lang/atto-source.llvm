// Standalone C++20 reference, not integrated into an Atto scheduler.
// One immutable token per wait. Trusted callers keep the object alive until
// all callbacks and publication have quiesced. No resetting/reuse in place.
#include <atomic>
#include <barrier>
#include <cassert>
#include <cstdint>
#include <iostream>
#include <optional>
#include <thread>
#include <array>
#include <algorithm>

struct Token {
    uint64_t descriptor, actor, generation, epoch;
    bool operator==(const Token&) const = default;
};
enum class Result : uint32_t { pending=0, admitted=1, cancelled=2, failed=3 };
enum class Action { rejected, deferred, publish };
class Gate {
    static constexpr uint32_t outcome_mask=3, retired=4, consumed=8;
    const Token token_;
    std::atomic<uint32_t> state_{0};
    static bool ready(uint32_t s) { return (s & retired) && (s & outcome_mask); }
public:
    explicit Gate(Token token): token_(token) {
        assert(token.descriptor && token.actor && token.generation && token.epoch);
    }
    // Only a trusted admission owner may settle the outcome: admission and
    // cancellation must already have been arbitrated by the channel itself.
    Action complete(Token supplied, Result outcome) noexcept {
        if (!(supplied==token_) || outcome==Result::pending ||
            static_cast<uint32_t>(outcome)>outcome_mask) return Action::rejected;
        auto s=state_.load(std::memory_order_acquire);
        for (;;) {
            if (s & outcome_mask) return Action::rejected;
            const auto next=s | static_cast<uint32_t>(outcome);
            if (state_.compare_exchange_weak(s,next,std::memory_order_acq_rel,
                                            std::memory_order_acquire))
                return ready(next) ? Action::publish : Action::deferred;
        }
    }
    // Called only after physical frame access ends. The release operation
    // makes those frame writes visible to the eventual publisher/dispatcher.
    Action retire(Token supplied) noexcept {
        if (!(supplied==token_)) return Action::rejected;
        auto s=state_.load(std::memory_order_acquire);
        for (;;) {
            if (s & retired) return Action::rejected;
            const auto next=s | retired;
            if (state_.compare_exchange_weak(s,next,std::memory_order_acq_rel,
                                            std::memory_order_acquire))
                return ready(next) ? Action::publish : Action::deferred;
        }
    }
    // Scheduler calls this ONLY after dequeuing the pre-reserved ready node.
    // It is not an alternate way of polling or publishing a runnable task.
    std::optional<Result> consume(Token supplied) noexcept {
        if (!(supplied==token_)) return {};
        auto s=state_.load(std::memory_order_acquire);
        for (;;) {
            if (!ready(s) || (s & consumed)) return {};
            if (state_.compare_exchange_weak(s,s|consumed,std::memory_order_acq_rel,
                                            std::memory_order_acquire))
                return static_cast<Result>(s & outcome_mask);
        }
    }
};
// A real runtime must reserve a no-fail queue node before parking and publish
// it exactly once when Action::publish is returned, with release/acquire queue
// handoff. Object reclamation and queue publication are outside this gate.
static void permutations() {
    const Token t{1,2,3,4};
    std::array<int,5> ops{0,1,2,3,4};
    unsigned histories=0;
    do {
        Gate g(t); unsigned publications=0;
        bool retired=false; Result winner=Result::pending;
        for (int op:ops) {
            Action a=Action::rejected;
            if(op==0) { a=g.retire(t); retired=true; }
            else if(op==1 || op==2) {
                auto v=op==1?Result::admitted:Result::failed;
                a=g.complete(t,v);
                if(winner==Result::pending) winner=v;
                else assert(a==Action::rejected);
            } else if(op==3) {
                a=g.complete(Token{1,2,3,5},Result::cancelled);
                assert(a==Action::rejected);
            } else {
                a=g.retire(Token{1,2,4,4}); assert(a==Action::rejected);
            }
            if(a==Action::publish) { assert(retired && winner!=Result::pending); ++publications; }
            assert(publications<=1);
        }
        assert(publications==1);
        assert(g.consume(t)==winner);
        assert(!g.consume(t)); assert(g.retire(t)==Action::rejected);
        assert(g.complete(t,Result::cancelled)==Action::rejected);
        ++histories;
    } while(std::next_permutation(ops.begin(),ops.end()));
    std::cout<<"PERMUTATIONS_PASS "<<histories<<'\n';
}
static void concurrent(unsigned rounds) {
    std::barrier sync(5);
    std::optional<Gate> gate;
    Token t{};
    uint64_t frame=0; // intentionally non-atomic, protected by release/acquire retirement
    std::atomic<unsigned> published{0};
    std::array<Action,4> actions{};
    std::array<std::thread,4> workers;
    for(unsigned w=0;w<4;++w) workers[w]=std::thread([&,w]{
        for(unsigned i=0;i<rounds;++i) {
            sync.arrive_and_wait();
            Action a;
            if(w==0) { frame=t.epoch ^ 0xabc123ULL; a=gate->retire(t); }
            else if(w==1) a=gate->complete(t,Result::admitted);
            else if(w==2) a=gate->complete(t,Result::failed);
            else a=gate->complete(Token{t.descriptor,t.actor,t.generation,t.epoch+1},Result::cancelled);
            actions[w]=a;
            if(a==Action::publish) {
                assert(frame==(t.epoch ^ 0xabc123ULL));
                published.fetch_add(1,std::memory_order_release);
            }
            sync.arrive_and_wait();
        }
    });
    unsigned admitted=0,failed=0,retire_publishes=0,completion_publishes=0;
    for(unsigned i=0;i<rounds;++i) {
        t=Token{1,2,3,uint64_t(i)+1}; gate.emplace(t); frame=0;
        published.store(0,std::memory_order_relaxed);
        sync.arrive_and_wait(); sync.arrive_and_wait();
        assert(published.load(std::memory_order_acquire)==1);
        assert(actions[3]==Action::rejected);
        assert((actions[1]==Action::rejected)!=(actions[2]==Action::rejected));
        assert(actions[0]!=Action::rejected);
        if(actions[0]==Action::publish) ++retire_publishes; else ++completion_publishes;
        auto expected=actions[1]==Action::rejected?Result::failed:Result::admitted;
        assert(!gate->consume(Token{1,2,4,t.epoch}));
        assert(gate->consume(t)==expected); assert(!gate->consume(t));
        if(expected==Result::admitted) ++admitted; else ++failed;
    }
    for(auto& w:workers)w.join();
    std::cout<<"CONCURRENT_PASS rounds="<<rounds<<" publications="<<rounds
             <<" stale_rejections="<<2*rounds<<" duplicate_consumptions_rejected="<<rounds
             <<" admitted="<<admitted<<" failed="<<failed
             <<" retire_publishes="<<retire_publishes<<" completion_publishes="<<completion_publishes<<'\n';
}
int main(){
    permutations();
    concurrent(20000);
}
