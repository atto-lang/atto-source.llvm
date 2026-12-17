#pragma once
#include <cstdint>
#include <type_traits>

namespace oreslang::runtime {
// Host-owned reducer. Callers serialize events and authenticate completion.
// A confirmed state certifies this protocol only, not allocator reclamation.
class ActorTerminalDrainGate final {
public:
    enum class Phase : std::uint8_t { waiting, draining, drained, reclaiming, confirmed, quarantined };
    enum class Event : std::uint8_t { claim, drain_ok, drain_failed, begin, confirm, cleanup_failed };
    constexpr bool apply(Event event) noexcept {
        switch (phase_) {
        case Phase::waiting:
            if (event == Event::claim) { phase_ = Phase::draining; return true; }
            break;
        case Phase::draining:
            if (event == Event::drain_ok) { phase_ = Phase::drained; return true; }
            if (event == Event::drain_failed) { phase_ = Phase::quarantined; return true; }
            break;
        case Phase::drained:
            if (event == Event::begin) { phase_ = Phase::reclaiming; return true; }
            break;
        case Phase::reclaiming:
            if (event == Event::confirm) { phase_ = Phase::confirmed; return true; }
            if (event == Event::cleanup_failed) { phase_ = Phase::quarantined; return true; }
            break;
        case Phase::confirmed:
        case Phase::quarantined:
            break;
        }
        return false;
    }
    constexpr Phase phase() const noexcept { return phase_; }
    constexpr bool refundable() const noexcept { return phase_ == Phase::confirmed; }
private:
    Phase phase_ = Phase::waiting;
};
static_assert(std::is_trivially_copyable_v<ActorTerminalDrainGate>);
} // namespace oreslang::runtime
