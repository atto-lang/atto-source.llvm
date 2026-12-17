#pragma once
#include "SingleSpaceGate.hpp"
#include <atomic>
#include <memory>
#include <optional>
#include <utility>

namespace oreslang::runtime {
// Trusted host composition. The caller establishes alias-closed space membership.
class SharedSpaceGate final {
    static constexpr unsigned sealed_count=65537, max_participants=65536;
    struct State {
        SingleSpaceGate gate;
        std::atomic<unsigned> participants{0};
    };
    const std::shared_ptr<State> state_;
    explicit SharedSpaceGate(std::shared_ptr<State> state):state_(std::move(state)){}
public:
    using Result=SingleSpaceGate::Result;
    // Move-only, owner-thread retirement receipt. Dropping an unretired
    // participant leaves debt deliberately; destruction is not quiescence.
    class Participant final {
        friend class SharedSpaceGate;
        std::shared_ptr<State> state_;
        explicit Participant(std::shared_ptr<State> state):state_(std::move(state)){}
    public:
        Participant(const Participant&)=delete;
        Participant& operator=(const Participant&)=delete;
        Participant(Participant&&)=default;
        Participant& operator=(Participant&&)=delete;
        bool retire() {
            if(!state_) return false;
            auto hold=state_;
            if(hold->gate.try_run([&]{hold->participants.fetch_sub(1,std::memory_order_acq_rel);})!=Result::ran)
                return false;
            state_.reset();return true;
        }
    };
    static SharedSpaceGate create_root_on_owner(){
        return SharedSpaceGate(std::make_shared<State>());
    }
    SharedSpaceGate(const SharedSpaceGate&)=default;
    SharedSpaceGate& operator=(const SharedSpaceGate&)=delete;
    bool same_space(const SharedSpaceGate& other) const noexcept {
        return state_.get()==other.state_.get();
    }
    template<class F> Result try_run(F&& f) const {
        auto hold=state_;
        return hold->gate.try_run(std::forward<F>(f));
    }
    std::optional<Participant> try_register() const {
        auto hold=state_;bool admitted=false;
        auto r=hold->gate.try_run([&]{
            auto n=hold->participants.load(std::memory_order_acquire);
            while(n<max_participants){
                if(hold->participants.compare_exchange_weak(n,n+1,std::memory_order_acq_rel)){
                    admitted=true;return;
                }
            }
        });
        if(r!=Result::ran||!admitted)return std::nullopt;
        return Participant(std::move(hold));
    }
    unsigned participants() const noexcept {
        auto n=state_->participants.load(std::memory_order_acquire);
        return n==sealed_count?0:n;
    }
    // CAS arbitrates registration vs sealing; no successful seal with debt.
    bool seal() const noexcept {
        unsigned expected=0;
        if(!state_->participants.compare_exchange_strong(expected,sealed_count,std::memory_order_acq_rel)
            && expected!=sealed_count)return false;
        state_->gate.seal();return true;
    }
    bool retired() const noexcept {return state_->gate.retired();}
};
} // namespace oreslang::runtime
