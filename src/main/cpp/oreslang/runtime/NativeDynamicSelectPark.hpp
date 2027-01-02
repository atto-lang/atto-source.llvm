#pragma once
#include "NativeActorScheduler.h"
#include <cstdint>
#include <limits>
#include <memory>

namespace oreslang::runtime {

// Host bridge for a self-resuming actor. The owner keeps the wait alive,
// authenticates WAKE against the saved registration (a live edit may
// already have changed the version or committed), then pumps if pending. Every
// successful park needs a fresh continuation generation. On STOP cancel
// retained waits before destroying the scheduler, including timer winners.
// A failed admission leaves the wait pending for explicit retry or cancel.
template<class Wait>
bool park_dynamic_select(Wait& wait, OresNativeActorScheduler* scheduler,
                         OresNativeActorRef actor, std::uint64_t slot,
                         std::uint64_t continuation_generation,
                         std::uint64_t code_generation,
                         std::uint64_t descriptor_generation) {
    if (!wait.pending() || !scheduler ||
        !ores_native_actor_scheduler_is_current_actor(scheduler,actor)) return false;
    auto ticket=std::make_shared<OresNativeWakeTicket>();
    return wait.park_if([scheduler,ticket]() noexcept {
        // Timer, cancellation and producer notifications share one credit.
        // A stale or retired ticket must never generate a fallback wake.
        (void)ores_native_actor_scheduler_publish_wake(scheduler,*ticket,ORES_NATIVE_WAKE_READY);
    },[&]() noexcept {
        const auto delay=wait.delay_ms();
        constexpr std::uint64_t scale=1000000;
        if (delay && (*delay<0 || std::uint64_t(*delay)>std::numeric_limits<std::uint64_t>::max()/scale))
            return false;
        if (!ores_native_actor_scheduler_reserve_wake(scheduler,actor,actor,slot,
                continuation_generation,code_generation,descriptor_generation,ticket.get())) return false;
        if (!ores_native_actor_scheduler_transfer_wake(scheduler,*ticket)) {
            ores_native_actor_scheduler_cancel_wake(scheduler,*ticket);
            return false;
        }
        if (delay && !ores_native_actor_scheduler_arm_wake_timer(scheduler,*ticket,std::uint64_t(*delay)*scale)) {
            ores_native_actor_scheduler_abort_transferred_wake(scheduler,*ticket);
            return false;
        }
        return true;
    });
}

} // namespace oreslang::runtime
