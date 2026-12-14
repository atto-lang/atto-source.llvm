#pragma once
#include "LeftRightSnapshotV1.h"

namespace oreslang {
// HOST_ONLY candidate: self-contained value copies, trusted distinct reader
// slots, caller-scoped revisions. No guest lowering or wait-free writer claim.
// Revisions belong to this store incarnation; never transfer them across stores.
template<class T, std::size_t N> class VersionedLeftRightSnapshotV1 final {
public:
    struct Snapshot { std::uint64_t revision; T value; };
    enum class Publish { published, stale, exhausted, repair_pending, busy };
private:
    using Inner = LeftRightSnapshotV1<Snapshot,N>;
    Inner inner_;
    std::uint64_t revision_;
    std::atomic_flag gate_ = ATOMIC_FLAG_INIT;
    struct Unlock { std::atomic_flag& flag; ~Unlock() { flag.clear(); } };
public:
    using Step = typename Inner::Step;
    using BudgetStep = typename Inner::BudgetStep;
    using ReadStatus = typename Inner::ReadStatus;
    explicit VersionedLeftRightSnapshotV1(const T& initial, std::uint64_t revision=0) noexcept
        : inner_(Snapshot{revision,initial}), revision_(revision) {}
    std::optional<Snapshot> try_read(std::size_t id) noexcept { return inner_.try_read(id); }
    std::optional<Snapshot> try_read_detailed(std::size_t id,ReadStatus& status) noexcept { return inner_.try_read_detailed(id,status); }
    Step try_step() noexcept { return inner_.try_step(); }
    BudgetStep try_step_budgeted(std::size_t max_slots) noexcept { return inner_.try_step_budgeted(max_slots); }
    Publish try_publish_if(std::uint64_t expected, const T& value) noexcept {
        if (gate_.test_and_set()) return Publish::busy;
        Unlock unlock{gate_};
        if (expected != revision_) return Publish::stale;
        if (revision_ == std::numeric_limits<std::uint64_t>::max()) return Publish::exhausted;
        const auto next = revision_ + 1;
        switch (inner_.try_publish(Snapshot{next,value})) {
            case Inner::Publish::published: revision_ = next; return Publish::published;
            case Inner::Publish::repair_pending: return Publish::repair_pending;
            case Inner::Publish::busy: return Publish::busy;
        }
        return Publish::busy;
    }
};
} // namespace oreslang
