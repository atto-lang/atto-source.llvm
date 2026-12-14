#pragma once

#include "oreslang/runtime/SupervisorFailureLane.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace oreslang {

/**
 * Native supervisor admission protocol.
 *
 * The native scheduler calls admit_turn() only while holding the supervisor's
 * existing logical actor-turn authority. This additional atomic lease catches
 * accidental overlapping callbacks, including when physical carriers change.
 *
 * It is not a substitute for native actor lowering or a scheduler backend.
 * Child carriers only reserve/publish/wake; guest hooks run in admit_turn().
 */
class SupervisorControlTurn final {
public:
    enum class Decision : std::uint8_t { Acknowledge, Escalate, Restart, Stop };
    // An explicit host receipt is required. Uncertain means the operation
    // MAY have occurred; never implicitly retry or acknowledge its child.
    enum class StopReceipt : std::uint8_t { Acknowledged, Uncertain };
    enum class Admitted : std::uint8_t { None, Control, User };
    enum class Effect : std::uint8_t { None, Stop, Restart, Escalate };
    // Local trusted recovery evidence only, never serialized or guest-issued.
    struct PendingEffect {
        SupervisorFailureLane::Delivery delivery;
        Effect kind;
    };

    struct Hooks {
        virtual ~Hooks() = default;
        virtual Decision on_throw(const SupervisorFailureLane::Failure&) = 0;
        virtual Decision on_raise(const SupervisorFailureLane::Failure&) = 0;
        virtual Decision on_panic(const SupervisorFailureLane::Failure&) = 0;
        virtual Decision on_cancel(const SupervisorFailureLane::Failure&) = 0;
        virtual Decision on_host_failure(const SupervisorFailureLane::Failure&) = 0;
        // Decision hooks above must be decision-only (no lifecycle effect).
        // Normal escalation return means applied; exception means uncertain.
        virtual void on_escalate(const SupervisorFailureLane::Failure&) = 0;
        // False is authoritative nonapplication, not timeout or uncertainty.
        // True means applied; any exception is uncertain and quarantined.
        virtual bool on_restart(const SupervisorFailureLane::Failure&) = 0;
        // Default fails closed for existing hosts without an authenticated
        // STOP implementation. Must only return Acknowledged after physical
        // finalization and authoritative host receipt.
        virtual StopReceipt on_stop(const SupervisorFailureLane::Failure&) {
            return StopReceipt::Uncertain;
        }
        virtual void on_user_turn() = 0;
    };

    explicit SupervisorControlTurn(std::size_t capacity,
                                   std::size_t restart_budget = 0,
                                   std::uint64_t restart_window_ticks = 0)
        : child_failures_(capacity),
          restart_budget_(restart_budget),
          restart_window_ticks_(restart_window_ticks),
          restart_ticks_(restart_budget, 0) {}
          restart_budget_(checked_restart_budget(restart_budget)),
          restart_window_ticks_(restart_window_ticks),
          restart_ticks_(restart_budget_, 0) {}

    void reserve_child(const SupervisorFailureLane::ActorKey& child) {
        std::lock_guard<std::mutex> lock(admission_mutex_);
        if (shutdown_fenced_) throw std::logic_error("child reservation after shutdown fence");
        child_failures_.reserve(child);
    }

    // Invoked on child termination; returns true exactly once per generation.
    // Throw/Raise/Panic remain distinct CONTROL kinds to the supervisor.
    bool publish_child(const SupervisorFailureLane::ActorKey& child,
                       SupervisorFailureLane::Kind kind,
                       std::string_view summary,
                       std::string_view parent_id = {},
                       std::optional<SupervisorFailureLane::Kind> origin = std::nullopt,
                       std::uint32_t origin_code = 0) {
        using Kind = SupervisorFailureLane::Kind;
        // Resolve the optional to a concrete, initialized value before
        // normalizing the terminal kind; do not forward optional storage.
        const Kind original = origin.value_or(kind);
        if (kind == Kind::Throw || kind == Kind::Raise) {
            // Mismatched supplied provenance must not be silently rewritten.
            if (original != kind) {
                throw std::invalid_argument("actor terminal origin contradicts effect");
            }
            kind = Kind::Panic;
        }
        const bool admitted = child_failures_.publish_preallocated(
            child, kind, summary, parent_id, original, origin_code);
        return admitted;
    }

    void retire_child(const SupervisorFailureLane::ActorKey& child) {
        child_failures_.retire_gracefully(child);
    }

    // Linearize readiness with publish_child() under the lane mutex.
    // A cached atomic ready bit can be cleared by a consumer *after* a
    // concurrent producer sets it, stranding a pending CONTROL event.
    bool urgent() const {
        return child_failures_.pending_count() != 0;
    }

    // Nonparking fence: exclude active logical turns and concurrent reservations.
    // Uncertain effects must be reconciled before committing shutdown.
    bool try_fence_shutdown() {
        if (lease_.test_and_set(std::memory_order_acquire)) return false;
        struct Release {
            std::atomic_flag& lease;
            ~Release() { lease.clear(std::memory_order_release); }
        } release{lease_};
        std::unique_lock<std::mutex> admission(admission_mutex_, std::try_to_lock);
        if (!admission.owns_lock() || effect_pending_) return false;
        shutdown_fenced_ = true;
        return true;
    }

    // Observers read only the atomic effect tag; receipt access is serialized.
    bool stop_quarantined() const noexcept {
        return quarantined_.load(std::memory_order_acquire) == Effect::Stop;
    }
    bool effect_quarantined() const noexcept {
        return quarantined_.load(std::memory_order_acquire) != Effect::None;
    }

    // Trusted owner snapshot, outside the active policy callback. Merely
    // possessing a receipt is NOT proof an external effect committed.
    std::optional<PendingEffect> pending_effect() {
        if (lease_.test_and_set(std::memory_order_acquire))
            throw std::logic_error("overlapping native supervisor recovery");
        struct Release {
            std::atomic_flag& lease;
            ~Release() { lease.clear(std::memory_order_release); }
        } release{lease_};
        return effect_pending_;
    }

    // Only a trusted host with authoritative applied-disposition evidence
    // may invoke this. The exact lane, attempt and operation must match.
    void confirm_effect(const PendingEffect& receipt) {
        if (lease_.test_and_set(std::memory_order_acquire))
            throw std::logic_error("overlapping native supervisor recovery");
        struct Release {
            std::atomic_flag& lease;
            ~Release() { lease.clear(std::memory_order_release); }
        } release{lease_};
        if (!effect_pending_ || receipt.kind != effect_pending_->kind ||
            !effect_pending_->delivery.same_attempt(receipt.delivery))
            throw std::logic_error("unmatched native supervisor effect receipt");
        settle_effect();
    }

    // Only a trusted host which has fenced the exact invocation and proved
    // it did not apply may invoke this. Timeout/transport failure is NOT proof.
    // Retire the receipt before making the original notice executable again.
    // No restart-budget refund: repeated failures cannot bypass intensity policy.
    void confirm_not_applied(const PendingEffect& receipt) {
        if (lease_.test_and_set(std::memory_order_acquire))
            throw std::logic_error("overlapping native supervisor recovery");
        struct Release {
            std::atomic_flag& lease;
            ~Release() { lease.clear(std::memory_order_release); }
        } release{lease_};
        if (!effect_pending_ || receipt.kind != effect_pending_->kind ||
            !effect_pending_->delivery.same_attempt(receipt.delivery))
            throw std::logic_error("unmatched native supervisor effect receipt");
        child_failures_.retry(effect_pending_->delivery);
        effect_pending_.reset();
        quarantined_.store(Effect::None, std::memory_order_release);
    }

    // Legacy trusted local STOP confirmation, first offer only. Not suitable
    // for remote ACK; a reoffered notice requires the exact attempt receipt.
    void confirm_stopped(const SupervisorFailureLane::ActorKey& child) {
        if (lease_.test_and_set(std::memory_order_acquire))
            throw std::logic_error("overlapping native supervisor STOP reconciliation");
        struct Release {
            std::atomic_flag& lease;
            ~Release() { lease.clear(std::memory_order_release); }
        } release{lease_};
        if (!effect_pending_ || effect_pending_->kind != Effect::Stop ||
            effect_pending_->delivery.reoffered() ||
            effect_pending_->delivery.notice().actor.id != child.id ||
            effect_pending_->delivery.notice().actor.generation != child.generation)
            throw std::logic_error("unmatched native supervisor STOP receipt");
        settle_effect();
    }

    std::size_t pending_count() const { return child_failures_.pending_count(); }
    std::size_t reserved_count() const { return child_failures_.reserved_count(); }
    std::size_t restarts_used() const noexcept { return restarts_used_; }
    std::size_t restarts_in_window() const noexcept { return restart_count_; }
    // These counters may be sampled from independent host telemetry threads
    // while the supervisor holds its exclusive CONTROL turn. Plain size_t
    // reads would race with consume_restart_slot() and are undefined in C++.
    std::size_t restarts_used() const noexcept {
        return restarts_used_.load(std::memory_order_relaxed);
    }
    std::size_t restarts_in_window() const noexcept {
        return restart_count_.load(std::memory_order_relaxed);
    }

    /**
     * At most one CONTROL event per admitted turn. CONTROL takes priority
     * over continuations and user mail; invoke this at the top of the actor
     * scheduler's existing single-flight turn before ordinary work.
     */
    Admitted admit_turn(Hooks& hooks, bool ordinary_mail_ready) {
        return admit_turn(hooks, ordinary_mail_ready, 0);
    }

    /**
     * Window-aware CONTROL admission. restart_tick is a caller-supplied
     * monotonic scheduler tick; no clock, thread or timer is created here.
     * A zero restart_window_ticks constructor preserves the legacy lifetime
     * restart budget. Windowed callers must provide nondecreasing ticks.
     */
    Admitted admit_turn(Hooks& hooks, bool ordinary_mail_ready,
                        std::uint64_t restart_tick) {
        if (lease_.test_and_set(std::memory_order_acquire)) {
            throw std::logic_error("overlapping native supervisor logical turns");
        }
        struct Release {
            std::atomic_flag& lease;
            ~Release() { lease.clear(std::memory_order_release); }
        } release{lease_};

        if (effect_pending_) {
            throw std::logic_error("native supervisor effect uncertain; reconcile before admitting a turn");
        }
        const auto next = child_failures_.poll_attempt();
        if (next) {
            try {
                const auto decision = dispatch(hooks, next->notice());
                switch (decision) {
                    case Decision::Acknowledge:
                        child_failures_.ack(*next);
                        break;
                    case Decision::Stop:
                        begin_effect(*next, Effect::Stop);
                        if (hooks.on_stop(next->notice()) == StopReceipt::Acknowledged)
                            settle_effect();
                        break;
                    case Decision::Restart:
                        // Restart admission is supervisor-scoped. With a
                        // configured window this is an intensity bound rather
                        // than a permanent lifetime fuse. A failed restart
                        // attempt still consumes its slot: retry storms must
                        // never bypass supervision policy.
                        if (!consume_restart_slot(restart_tick)) {
                            hooks.on_escalate(*next);
                        } else if (!hooks.on_restart(*next)) {
                            hooks.on_escalate(*next);
                        // Materialize the retained receipt before consuming
                        // restart budget or invoking the host.
                        begin_effect(*next, Effect::Restart);
                        if (!shutdown_fenced_ && consume_restart_slot(restart_tick) &&
                                hooks.on_restart(next->notice())) {
                            settle_effect();
                        } else {
                            // No restart admission or authoritative false:
                            // escalation is a distinct effect on this notice.
                            effect_pending_->kind = Effect::Escalate;
                            quarantined_.store(Effect::Escalate, std::memory_order_release);
                            hooks.on_escalate(next->notice());
                            settle_effect();
                        }
                        break;
                    case Decision::Escalate:
                    default:
                        begin_effect(*next, Effect::Escalate);
                        hooks.on_escalate(next->notice());
                        settle_effect();
                        break;
                }
            } catch (...) {
                // Retry only a decision-only failure or receipt allocation
                // failure before any lifecycle callback could run. An effect
                // exception (including after commitment) retains escrow.
                if (!effect_pending_) child_failures_.retry(*next);
                throw;
            }
            return Admitted::Control;
        }
        if (!ordinary_mail_ready || shutdown_fenced_) return Admitted::None;
        hooks.on_user_turn();
        return Admitted::User;
    }

private:
    void begin_effect(const SupervisorFailureLane::Delivery& delivery, Effect kind) {
        // Copy may allocate. If it throws, no effect has started.
        effect_pending_.emplace(PendingEffect{delivery, kind});
        quarantined_.store(kind, std::memory_order_release);
    }

    void settle_effect() {
        child_failures_.ack(effect_pending_->delivery);
        effect_pending_.reset();
        quarantined_.store(Effect::None, std::memory_order_release);
    }

    static std::size_t checked_restart_budget(std::size_t budget) {
        // A malformed host CONTROL policy must fail before constructing an
        // unbounded restart history vector. Restart is a policy quota, not
        // permission to allocate SIZE_MAX bytes on supervisor admission.
        constexpr std::size_t max_restart_history = 1024;
        if (budget > max_restart_history)
            throw std::invalid_argument("native supervisor restart budget exceeds 1024");
        return budget;
    }

    bool consume_restart_slot(std::uint64_t now) noexcept {
        if (restart_budget_ == 0) return false;
        if (restart_window_ticks_ == 0) {
            if (restarts_used_ >= restart_budget_) return false;
            ++restarts_used_;
            return true;
        }

        // A regressing scheduler tick is not trustworthy restart evidence.
        // Fail closed by denying this restart rather than throwing/retrying
        // the same CONTROL event forever.
        if (restart_count_ != 0 && now < last_restart_tick_) return false;

        while (restart_count_ != 0) {
            const std::uint64_t oldest = restart_ticks_[restart_head_];
            if (now < oldest || now - oldest < restart_window_ticks_) break;
            restart_head_ = (restart_head_ + 1) % restart_budget_;
            --restart_count_;
        }
        if (restart_count_ >= restart_budget_) return false;

        const std::size_t index =
                (restart_head_ + restart_count_) % restart_budget_;
        restart_ticks_[index] = now;
        ++restart_count_;
        last_restart_tick_ = now;
        ++restarts_used_;
        return true;
    }

    static Decision dispatch(Hooks& hooks,
                             const SupervisorFailureLane::Failure& failure) {
        switch (failure.kind) {
            case SupervisorFailureLane::Kind::Throw: return hooks.on_throw(failure);
            case SupervisorFailureLane::Kind::Raise: return hooks.on_raise(failure);
            case SupervisorFailureLane::Kind::Panic: return hooks.on_panic(failure);
            case SupervisorFailureLane::Kind::Cancel: return hooks.on_cancel(failure);
            case SupervisorFailureLane::Kind::HostFailure:
                return hooks.on_host_failure(failure);
        }
        throw std::logic_error("unknown native effect kind");
    }

    SupervisorFailureLane child_failures_;
    const std::size_t restart_budget_;
    const std::uint64_t restart_window_ticks_;
    std::vector<std::uint64_t> restart_ticks_;
    std::size_t restart_head_ = 0;
    std::size_t restart_count_ = 0;
    std::uint64_t last_restart_tick_ = 0;
    std::size_t restarts_used_ = 0; // lifetime telemetry; single-writer CONTROL turn
    std::atomic<std::size_t> restart_count_{0};
    std::uint64_t last_restart_tick_ = 0;
    std::atomic<std::size_t> restarts_used_{0}; // one CONTROL writer; concurrent host observers
    // Written under both locks; reservation and policy readers hold their respective lock.
    bool shutdown_fenced_ = false;
    std::mutex admission_mutex_;
    std::atomic_flag lease_ = ATOMIC_FLAG_INIT;
    // Supervisor logical-turn owned, not a guest ActorRef or public token.
    // Retained on uncertain STOP, restart or escalation for explicit recovery.
    std::optional<PendingEffect> effect_pending_;
    std::atomic<Effect> quarantined_{Effect::None};

};

} // namespace oreslang
