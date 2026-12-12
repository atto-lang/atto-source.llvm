#pragma once
#include "CbcDropOrderV1.hpp"
namespace atto_cbc_v1 {
// Borrowed callback contexts must remain valid until execution returns.
// Serialized use only; callbacks must be synchronous, noexcept and must not
// mutate the executor or destroy other resources. No implicit ownership transfer.
template<std::size_t N> class DropExecutor final {
public:
    using Graph=DropGraph<N>;
    using Mask=typename Graph::Mask;
    using Callback=void(*)(void*) noexcept;
    struct Action { Callback call=nullptr; void* context=nullptr; };
    enum class Result { rejected, busy, completed, already_completed };
private:
    enum class Phase { ready, rejected, running, done };
    std::optional<typename Graph::Plan> plan_;
    std::array<Action,N> actions_;
    Mask live_;
    Phase phase_=Phase::ready;
public:
    DropExecutor(const Graph& graph, Mask live, const std::array<Action,N>& actions) noexcept
        : plan_(graph.plan(live)), actions_(actions), live_(live) {
        if(!plan_)phase_=Phase::rejected;
        else for(unsigned i=0;i<N;++i)if((live & (Mask{1}<<i))&&!actions_[i].call)phase_=Phase::rejected;
    }
    DropExecutor(const DropExecutor&)=delete;
    DropExecutor& operator=(const DropExecutor&)=delete;
    DropExecutor(DropExecutor&&)=delete;
    DropExecutor& operator=(DropExecutor&&)=delete;
    [[nodiscard]] Mask remaining() const noexcept {return live_;}
    [[nodiscard]] Result run() noexcept {
        if(phase_==Phase::rejected)return Result::rejected;
        if(phase_==Phase::running)return Result::busy;
        if(phase_==Phase::done)return Result::already_completed;
        phase_=Phase::running;
        for(std::size_t i=0;i<plan_->count;++i){
            auto u=plan_->order[i];
            actions_[u].call(actions_[u].context);
            live_ &= ~(Mask{1}<<u);
        }
        phase_=Phase::done;
        return Result::completed;
    }
};
}
