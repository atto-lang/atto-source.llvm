#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace atto::coverage_v1 {
using Digest = std::array<std::uint8_t,32>;
enum class Status { Pending, Complete, Saturated };
enum class Stop { Normal, Cancel, Panic };
template<std::size_t N> struct Receipt {
    std::uint64_t incarnation;
    Digest map, session;
    Status status;
    std::array<std::uint32_t,N> hits;
};
// Serialized, trusted coordinator substrate. Drain and cleanup acknowledgments
// must come from the real scheduler, not from guest claims. No allocation,
// locking, reset, authentication, or proof of actual cleanup is supplied here.
template<std::size_t N, std::size_t M> class Cohort final {
    static_assert(N>0 && M>0);
    enum class Phase { Active, Retiring, Drained, Cleaning, Cleaned, Failed, Receipted };
    struct Entry { std::uint64_t id=0; Phase phase=Phase::Active; };
    const Digest map_, session_;
    std::array<Entry,M> entries_{};
    std::array<std::uint32_t,N> sum_{};
    std::size_t used_=0;
    bool frozen_=false, published_=false;
    Entry* find(std::uint64_t id) noexcept {
        for(std::size_t i=0;i<used_;++i) if(entries_[i].id==id) return &entries_[i];
        return nullptr;
    }
    bool advance(std::uint64_t id, Phase from, Phase to) noexcept {
        auto* e=find(id);
        if(!e || e->phase!=from) return false;
        e->phase=to; return true;
    }
    static constexpr auto max=std::numeric_limits<std::uint32_t>::max();
public:
    Cohort(Digest map,Digest session) noexcept : map_(map),session_(session) {}
    Cohort(const Cohort&)=delete;
    Cohort& operator=(const Cohort&)=delete;
    bool admit(std::uint64_t id) noexcept {
        if(frozen_ || used_==M || id==0 || (used_ && id<=entries_[used_-1].id)) return false;
        entries_[used_++]={id,Phase::Active}; return true;
    }
    void freeze() noexcept { frozen_=true; }
    bool retire(std::uint64_t id,Stop why) noexcept {
        if(why!=Stop::Normal && why!=Stop::Cancel && why!=Stop::Panic) return false;
        return advance(id,Phase::Active,Phase::Retiring);
    }
    bool writers_drained(std::uint64_t id) noexcept { return advance(id,Phase::Retiring,Phase::Drained); }
    bool claim_cleanup(std::uint64_t id) noexcept { return advance(id,Phase::Drained,Phase::Cleaning); }
    bool finish_cleanup(std::uint64_t id,bool ok) noexcept { return advance(id,Phase::Cleaning,ok?Phase::Cleaned:Phase::Failed); }
    bool submit(const Receipt<N>& r) noexcept {
        auto* e=find(r.incarnation);
        if(!e || e->phase!=Phase::Cleaned || r.map!=map_ || r.session!=session_ ||
           (r.status!=Status::Complete && r.status!=Status::Saturated)) return false;
        bool saturated=false;
        for(auto v:r.hits) saturated=saturated || v==max;
        if(saturated!=(r.status==Status::Saturated)) return false;
        for(std::size_t i=0;i<N;++i) sum_[i]=r.hits[i]>max-sum_[i]?max:sum_[i]+r.hits[i];
        e->phase=Phase::Receipted; return true;
    }
    // Repeatable diagnostic read, even after local publication.
    // Pending or failed cleanup leaves output unchanged.
    std::optional<Status> snapshot(std::array<std::uint32_t,N>& out) const noexcept {
        if(!frozen_ || !used_) return std::nullopt;
        for(std::size_t i=0;i<used_;++i) if(entries_[i].phase!=Phase::Receipted) return std::nullopt;
        out=sum_;
        for(auto v:sum_) if(v==max) return Status::Saturated;
        return Status::Complete;
    }
    // Once-only local handoff; external durable delivery is a separate contract.
    std::optional<Status> publish(std::array<std::uint32_t,N>& out) noexcept {
        if(published_) return std::nullopt;
        const auto status=snapshot(out);
        if(status) published_=true;
        return status;
    }
};
} // namespace atto::coverage_v1
