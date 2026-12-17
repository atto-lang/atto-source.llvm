#pragma once
#include "VersionedLeftRightSnapshotV1.h"
#include <memory>

namespace oreslang {
// HOST candidate for self-contained values. Allocation of the identity occurs
// at construction; copying tokens retains identity, not the store or a reader
// ticket. Trusted callers must join all accesses before destroying the store.
// T must not contain borrowed or independently mutable pointers/references.
// No wait-free claim: shared_ptr refcounts and the writer gate may contend.
template<class T, std::size_t N> class OwnedVersionedLeftRightSnapshotV1 final {
    struct Identity {};
    using Inner=VersionedLeftRightSnapshotV1<T,N>;
    const std::shared_ptr<const Identity> identity_=std::make_shared<Identity>();
    Inner inner_;
public:
    class Snapshot {
        friend class OwnedVersionedLeftRightSnapshotV1;
        std::shared_ptr<const Identity> owner_;
        typename Inner::Snapshot data_;
        Snapshot(std::shared_ptr<const Identity> owner,
                 const typename Inner::Snapshot& data) noexcept
            : owner_(std::move(owner)),data_(data) {}
    public:
        std::uint64_t revision() const noexcept { return data_.revision; }
        T value() const noexcept { return data_.value; }
    };
    enum class Publish { published, foreign, stale, exhausted, repair_pending, busy };
    using Step=typename Inner::Step;
    using BudgetStep = typename Inner::BudgetStep;
    using ReadStatus = typename Inner::ReadStatus;
    explicit OwnedVersionedLeftRightSnapshotV1(const T& initial,std::uint64_t revision=0)
        : inner_(initial,revision) {}
    OwnedVersionedLeftRightSnapshotV1(const OwnedVersionedLeftRightSnapshotV1&)=delete;
    OwnedVersionedLeftRightSnapshotV1& operator=(const OwnedVersionedLeftRightSnapshotV1&)=delete;
    std::optional<Snapshot> try_read(std::size_t id) noexcept {
        ReadStatus status;
        return try_read_detailed(id,status);
    }
    std::optional<Snapshot> try_read_detailed(std::size_t id,ReadStatus& status) noexcept {
        const auto data=inner_.try_read_detailed(id,status);
        if(!data)return std::nullopt;
        return Snapshot(identity_,*data);
    }
    Step try_step() noexcept { return inner_.try_step(); }
    BudgetStep try_step_budgeted(std::size_t max_slots) noexcept { return inner_.try_step_budgeted(max_slots); }
    Publish try_publish_if(const Snapshot& expected,const T& value) noexcept {
        if(expected.owner_!=identity_)return Publish::foreign;
        switch(inner_.try_publish_if(expected.data_.revision,value)){
            case Inner::Publish::published:return Publish::published;
            case Inner::Publish::stale:return Publish::stale;
            case Inner::Publish::exhausted:return Publish::exhausted;
            case Inner::Publish::repair_pending:return Publish::repair_pending;
            case Inner::Publish::busy:return Publish::busy;
        }
        return Publish::busy;
    }
};
} // namespace oreslang
