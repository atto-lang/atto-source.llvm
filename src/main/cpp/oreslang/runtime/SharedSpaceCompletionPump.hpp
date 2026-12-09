#pragma once
#include "OwnerCompletionPump.hpp"
#include "SharedSpaceDispatch.hpp"

namespace oreslang::runtime {
// Trusted host adapter. The producer must retain this object until all calls
// finish. Cancel means the host has already settled external ownership, not
// merely requested cancellation of physical I/O. No raw pump escape hatch.
template<std::size_t N, std::uint64_t G=std::numeric_limits<std::uint64_t>::max()>
class SharedSpaceCompletionPump final {
    using Pump=OwnerCompletionPump<N,G>;
    Pump pump_;
    SharedSpaceDispatch dispatch_;
    void require_owner_idle(){
        if(!pump_.can_dispatch_here())throw std::logic_error("completion pump owner or dispatch unavailable");
    }
public:
    using Ticket=typename Pump::Ticket;
    using Result=typename Pump::Result;
    explicit SharedSpaceCompletionPump(const SharedSpaceGate& root):dispatch_(root){
        dispatch_.attach_participant();
    }
    SharedSpaceCompletionPump(const SharedSpaceCompletionPump&)=delete;
    SharedSpaceCompletionPump& operator=(const SharedSpaceCompletionPump&)=delete;
    std::optional<Ticket> reserve(){return pump_.reserve();}
    bool complete(const Ticket& t,std::uint64_t value){return pump_.complete(t,value);}
    bool cancel(const Ticket& t){return pump_.cancel(t);}
    void seal(){pump_.seal();}
    template<class F> Result run_one(F&& f){
        require_owner_idle();
        return dispatch_.run([&]{return pump_.run_one(std::chrono::milliseconds(0),std::forward<F>(f));});
    }
    void retire(){
        require_owner_idle();
        if(!pump_.sealed_and_drained())throw std::logic_error("completion pump not quiescent");
        // Terminal predicate is stable; no admission between check and detach.
        dispatch_.retire_participant();
    }
};
} // namespace oreslang::runtime
