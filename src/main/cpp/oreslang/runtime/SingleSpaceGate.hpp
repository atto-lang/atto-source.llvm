#pragma once
#include <atomic>
#include <memory>
#include <utility>

namespace oreslang::runtime {
// Host-only fixed-owner single-space gate. One gate per alias-closed space.
// Construct on the owner lane. The host must retain the gate through physical
// exit of all callers. No guest pointer or callback authority is granted here.
class SingleSpaceGate {
    static constexpr unsigned active=1, sealed=2;
    struct Identity {};
    static std::shared_ptr<const Identity>& identity() noexcept {
        static thread_local std::shared_ptr<const Identity> id;
        return id;
    }
    static std::shared_ptr<const Identity> bind_owner() {
        auto& id=identity();
        if (!id) id=std::make_shared<const Identity>();
        return id;
    }
    // Retaining the identity prevents ABA even after the owner thread exits.
    const std::shared_ptr<const Identity> owner_=bind_owner();
    std::atomic<unsigned> state_{0};
    struct Exit {
        std::atomic<unsigned>& state;
        ~Exit() noexcept { state.fetch_and(~active,std::memory_order_release); }
    };
public:
    enum class Result { ran, foreign, busy, closed };
    SingleSpaceGate()=default;
    SingleSpaceGate(const SingleSpaceGate&)=delete;
    SingleSpaceGate& operator=(const SingleSpaceGate&)=delete;
    template<class F> Result try_run(F&& f) {
        // Foreign callback producers must queue an event, not enter guest.
        // Non-owner check does not allocate a thread identity.
        if (identity().get()!=owner_.get()) return Result::foreign;
        unsigned expected=0;
        if (!state_.compare_exchange_strong(expected,active,
                    std::memory_order_acquire,std::memory_order_relaxed))
            return (expected&sealed)?Result::closed:Result::busy;
        Exit exit{state_};
        std::forward<F>(f)();
        return Result::ran;
    }
    // Seal is nonblocking. In-flight work is not physically retired by seal.
    void seal() noexcept { state_.fetch_or(sealed,std::memory_order_acq_rel); }
    bool retired() const noexcept {
        return state_.load(std::memory_order_acquire)==sealed;
    }
};
} // namespace oreslang::runtime
