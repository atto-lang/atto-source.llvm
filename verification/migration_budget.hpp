#pragma once
#include <cstdint>

// One budget per ready generation; callers serialize with the actor lock.
class MigrationBudget {
    uint64_t generation_ = 0;
    unsigned used_ = 0;
public:
    static constexpr unsigned limit = 2;
    bool reset(uint64_t generation) noexcept {
        if (generation <= generation_) return false;
        generation_ = generation;
        used_ = 0;
        return true;
    }
    bool permits(uint64_t generation) const noexcept {
        return generation != 0 && generation == generation_ && used_ < limit;
    }
    bool consume(uint64_t generation) noexcept {
        if (!permits(generation)) return false;
        ++used_;
        return true;
    }
    unsigned used() const noexcept { return used_; }
};
