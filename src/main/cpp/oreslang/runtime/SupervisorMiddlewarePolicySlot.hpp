#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

namespace oreslang::runtime {
// Trusted owner-lane retention component; callers serialize ALL access.
// Scope IDs must be unique across slot lifetimes, allocated by the supervisor.
// A receipt is not authentication or evidence of physical code reclamation.
template<class Policy, std::size_t G, std::size_t P>
class SupervisorMiddlewarePolicySlot final {
    static_assert(G > 0 && P > 0, "positive retention bounds required");
    using Id = std::int64_t;
    using Snapshot = std::shared_ptr<const Policy>;
    struct Entry { Id generation = 0; Snapshot policy; std::size_t pins = 0; };
    struct Pin { Id serial = 0; std::size_t entry = 0; };
    std::array<Entry,G> entries_{};
    std::array<Pin,P> pins_{};
    const Id scope_;
    Id generation_, serial_ = 0;
    std::size_t current_ = 0, count_ = 0;
    bool sealed_ = false;
public:
    struct Receipt { Id scope, generation, serial; };
    SupervisorMiddlewarePolicySlot(Id scope, Id generation, Snapshot initial)
        : scope_(scope), generation_(generation) {
        if (scope < 1 || generation < 1 || !initial) throw std::invalid_argument("invalid slot");
        entries_[0] = Entry{generation,std::move(initial),0};
    }
    SupervisorMiddlewarePolicySlot(const SupervisorMiddlewarePolicySlot&) = delete;
    SupervisorMiddlewarePolicySlot& operator=(const SupervisorMiddlewarePolicySlot&) = delete;
    SupervisorMiddlewarePolicySlot(SupervisorMiddlewarePolicySlot&&) = delete;
    SupervisorMiddlewarePolicySlot& operator=(SupervisorMiddlewarePolicySlot&&) = delete;
    Id generation() const noexcept { return generation_; }
    std::size_t active_pins() const noexcept { return count_; }
    bool sealed() const noexcept { return sealed_; }
    bool drained() const noexcept { return sealed_ && count_ == 0; }
    std::size_t retained() const noexcept {
        std::size_t n = 0; for (const auto& e: entries_) if (e.policy) ++n; return n;
    }
    bool retains(Id generation) const noexcept {
        for (const auto& e: entries_) if (e.policy && e.generation == generation) return true;
        return false;
    }
    std::optional<Receipt> acquire() noexcept {
        if (sealed_ || count_ == P || serial_ == std::numeric_limits<Id>::max()) return {};
        for (auto& pin: pins_) if (!pin.serial) {
            pin = Pin{++serial_,current_}; ++count_; ++entries_[current_].pins;
            return Receipt{scope_,generation_,pin.serial};
        }
        return {};
    }
    Snapshot policy(Receipt r) const noexcept {
        if (r.scope != scope_ || r.serial < 1) return {};
        for (const auto& pin: pins_) if (pin.serial == r.serial) {
            const auto& e = entries_[pin.entry];
            if (e.generation == r.generation) return e.policy;
        }
        return {};
    }
    bool publish(Id expected, Snapshot replacement) noexcept {
        if (!replacement || sealed_ || expected != generation_ || generation_ == std::numeric_limits<Id>::max()) return false;
        std::size_t next = G;
        if (!entries_[current_].pins) next = current_;
        else for (std::size_t i=0;i<G;++i) if (!entries_[i].policy) { next=i; break; }
        if (next == G) return false;
        // Hold the displaced snapshot until all state changes are complete.
        auto displaced = std::move(entries_[next].policy);
        entries_[next] = Entry{++generation_,std::move(replacement),0};
        current_ = next;
        return true;
    }
    void seal() noexcept {
        if (sealed_) return;
        sealed_ = true;
        if (!entries_[current_].pins) {
            auto displaced = std::move(entries_[current_].policy);
            entries_[current_] = Entry{};
        }
    }
    // Only the trusted owner calls this after actual cleanup; observer
    // cancellation or logical result completion cannot substitute for it.
    bool release_after_cleanup(Receipt r) noexcept {
        if (r.scope != scope_ || r.serial < 1) return false;
        for (auto& pin: pins_) if (pin.serial == r.serial) {
            const auto index = pin.entry;
            auto& e = entries_[index];
            if (e.generation != r.generation) return false;
            pin = Pin{}; --count_; --e.pins;
            if (!e.pins && (sealed_ || index != current_)) {
                auto displaced = std::move(e.policy);
                e = Entry{};
            }
            return true;
        }
        return false;
    }
};
} // namespace oreslang::runtime
