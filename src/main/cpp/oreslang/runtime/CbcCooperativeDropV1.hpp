#pragma once
#include "CbcDropOrderV1.hpp"
namespace atto_cbc_v1 {
// Serialized, cooperative cleanup: cancellation records the outcome but never
// discards pending cleanup. Caller must retain contexts and drive to completion.
// Callbacks must return synchronously, noexcept; only request_cancel and read-only
// observation are permitted during callbacks (advance rejects reentry).
template<std::size_t N> class CooperativeDrop final {
public:
    using Graph=DropGraph<N>;
    using Mask=typename Graph::Mask;
    using Callback=void(*)(void*) noexcept;
    struct Action { Callback call=nullptr; void* context=nullptr; };
    enum class Result { rejected, busy, paused, completed, cancelled, already_completed };
private:
    enum class Phase { ready, rejected, running, done };
    std::optional<typename Graph::Plan> plan_;
    std::array<Action,N> actions_;
    Mask live_;
    std::size_t cursor_=0;
    bool cancelled_=false;
    Phase phase_=Phase::ready;
public:
    CooperativeDrop(const Graph& graph, Mask live, const std::array<Action,N>& actions) noexcept
        : plan_(graph.plan(live)), actions_(actions), live_(live) {
        if(!plan_)phase_=Phase::rejected;
        else for(unsigned i=0;i<N;++i)if((live&(Mask{1}<<i))&&!actions_[i].call)phase_=Phase::rejected;
    }
    CooperativeDrop(const CooperativeDrop&)=delete;
    CooperativeDrop& operator=(const CooperativeDrop&)=delete;
    CooperativeDrop(CooperativeDrop&&)=delete;
    CooperativeDrop& operator=(CooperativeDrop&&)=delete;
    [[nodiscard]] Mask remaining() const noexcept {return live_;}
    [[nodiscard]] bool cancellation_requested() const noexcept {return cancelled_;}
    [[nodiscard]] bool request_cancel() noexcept {
        if(phase_==Phase::rejected||phase_==Phase::done||cancelled_)return false;
        cancelled_=true;return true;
    }
    [[nodiscard]] Result advance(std::size_t budget) noexcept {
        if(phase_==Phase::rejected)return Result::rejected;
        if(phase_==Phase::running)return Result::busy;
        if(phase_==Phase::done)return Result::already_completed;
        phase_=Phase::running;
        while(budget&&cursor_<plan_->count){
            auto u=plan_->order[cursor_];
            actions_[u].call(actions_[u].context);
            live_ &= ~(Mask{1}<<u);
            ++cursor_;--budget;
        }
        if(cursor_==plan_->count){phase_=Phase::done;return cancelled_?Result::cancelled:Result::completed;}
        phase_=Phase::ready;return Result::paused;
    }
};
}
