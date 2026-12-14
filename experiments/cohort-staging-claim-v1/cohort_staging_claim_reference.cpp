#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <mutex>

// Standalone native reference, not an actor registry or resource authority.
// An opaque handle is modeled by a nonzero scalar; production must bind it
// to an actual reserved cohort and an independently authorized episode.
class CohortStagingClaim {
public:
    enum class Phase : unsigned { unclaimed, reserving, staged, discarding, closed };
    explicit CohortStagingClaim(std::int64_t episode) : episode_(episode) {
        if (episode <= 0) std::abort();
    }
    bool begin(std::int64_t episode) {
        std::lock_guard lock(mu_);
        if (episode != episode_ || phase_ != Phase::unclaimed) return false;
        phase_ = Phase::reserving; return true;
    }
    bool finish_reservation(std::uintptr_t handle) {
        std::lock_guard lock(mu_);
        if (phase_ != Phase::reserving || handle == 0) return false;
        handle_ = handle; phase_ = Phase::staged; return true;
    }
    bool fail_reservation() {
        std::lock_guard lock(mu_);
        if (phase_ != Phase::reserving) return false;
        phase_ = Phase::closed; return true;
    }
    std::uintptr_t take_for_discard(std::int64_t episode) {
        std::lock_guard lock(mu_);
        if (episode != episode_ || phase_ != Phase::staged) return 0;
        auto owned = handle_; handle_ = 0; phase_ = Phase::discarding; return owned;
    }
    bool finish_discard() {
        std::lock_guard lock(mu_);
        if (phase_ != Phase::discarding) return false;
        phase_ = Phase::closed; return true;
    }
    Phase phase() {
        std::lock_guard lock(mu_); return phase_;
    }
private:
    const std::int64_t episode_;
    std::mutex mu_;
    Phase phase_ = Phase::unclaimed;
    std::uintptr_t handle_ = 0;
};

int main() {
    // Transition-table oracle independent of the method implementation.
    // -1 = rejected, otherwise the exact resulting phase ordinal.
    constexpr std::array<std::array<int, 8>, 5> table{{
        {{ 1, -1, -1, -1, -1, -1, -1, -1 }},
        {{-1, -1,  2, -1,  4, -1, -1, -1 }},
        {{-1, -1, -1, -1, -1,  3, -1, -1 }},
        {{-1, -1, -1, -1, -1, -1, -1,  4 }},
        {{-1, -1, -1, -1, -1, -1, -1, -1 }}
    }};
    constexpr unsigned histories = 32768; // 8^5
    unsigned accepted = 0, rejected = 0;
    for (unsigned h = 0; h < histories; ++h) {
        CohortStagingClaim claim(17);
        unsigned model = 0, encoded = h;
        for (unsigned i = 0; i < 5; ++i) {
            unsigned op = encoded & 7U; encoded >>= 3U;
            bool ok = false;
            switch (op) {
                case 0: ok = claim.begin(17); break;
                case 1: ok = claim.begin(18); break;
                case 2: ok = claim.finish_reservation(123); break;
                case 3: ok = claim.finish_reservation(0); break;
                case 4: ok = claim.fail_reservation(); break;
                case 5: { auto owned = claim.take_for_discard(17);
                    if (owned != 0 && owned != 123) std::abort();
                    ok = owned != 0; break; }
                case 6: ok = claim.take_for_discard(18) != 0; break;
                case 7: ok = claim.finish_discard(); break;
            }
            const int expected = table[model][op];
            if (ok != (expected >= 0)) std::abort();
            if (ok) { model = static_cast<unsigned>(expected); ++accepted; }
            else ++rejected;
            if (static_cast<unsigned>(claim.phase()) != model) std::abort();
        }
    }
    std::cout << "PASS COHORT_STAGING_TRACES histories=" << histories
              << " transitions=" << histories * 5 << " accepted=" << accepted
              << " denied=" << rejected << '\n';
}
