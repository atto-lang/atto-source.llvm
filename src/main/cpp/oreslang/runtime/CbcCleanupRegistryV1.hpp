#pragma once
#include "CbcOwnedDropV1.hpp"
#include <limits>
namespace atto_cbc_v1 {
// Fixed-capacity serialized scheduler reference. Handles are valid only during
// their registry's lifetime. Never reuse a generation; exhausted slots retire.
// Callback contexts must outlive the registry. Callbacks must return and must
// not destroy the registry. Registry mutation during callbacks is rejected.
template<class T, std::size_t N, std::size_t Slots, class Generation=std::uint64_t>
class CleanupRegistry final {
    static_assert(Slots>0 && std::is_integral_v<Generation> && std::is_unsigned_v<Generation> && !std::is_same_v<Generation,bool>);
    using Owner=OwnedDrop<T,N>;
    struct Slot { Generation generation=1; std::optional<Owner> owner; };
    std::array<Slot,Slots> slots_{};
    std::size_t next_=0;
    bool busy_=false;
public:
    using Graph=typename Owner::Graph;
    using Owners=typename Owner::Owners;
    enum class Tick { idle, busy, paused, completed, cancelled };
    class Handle final {
        friend class CleanupRegistry;
        const CleanupRegistry* registry_;
        std::size_t index_;
        Generation generation_;
        Handle(const CleanupRegistry* r,std::size_t i,Generation g) noexcept:registry_(r),index_(i),generation_(g){}
    public:
        [[nodiscard]] std::size_t slot() const noexcept{return index_;}
        [[nodiscard]] Generation generation() const noexcept{return generation_;}
    };
    CleanupRegistry()=default;
    CleanupRegistry(const CleanupRegistry&)=delete;
    CleanupRegistry& operator=(const CleanupRegistry&)=delete;
    CleanupRegistry(CleanupRegistry&&)=delete;
    CleanupRegistry& operator=(CleanupRegistry&&)=delete;
    ~CleanupRegistry() noexcept {
        busy_=true;
        for(auto& s:slots_)s.owner.reset();
    }
    [[nodiscard]] bool contains(const Handle& h) const noexcept {
        if(busy_||h.registry_!=this||h.index_>=Slots)return false;
        const auto& s=slots_[h.index_];return s.owner.has_value()&&s.generation==h.generation_;
    }
    [[nodiscard]] std::optional<Handle> admit(const Graph& graph,Owners& incoming) noexcept {
        if(busy_)return std::nullopt;
        for(std::size_t i=0;i<Slots;++i){auto& s=slots_[i];
            if(s.owner||s.generation==std::numeric_limits<Generation>::max())continue;
            s.owner.emplace(graph,incoming);
            if(!s.owner->valid()){s.owner.reset();return std::nullopt;}
            return Handle(this,i,s.generation);
        }
        return std::nullopt;
    }
    [[nodiscard]] bool request_cancel(const Handle& h) noexcept {
        return contains(h)&&slots_[h.index_].owner->request_cancel();
    }
    // Advance one occupied slot per tick; rotate even on zero budget.
    [[nodiscard]] Tick tick(std::size_t budget) noexcept {
        if(busy_)return Tick::busy;
        for(std::size_t scanned=0;scanned<Slots;++scanned){
            auto i=next_;next_=(next_+1)%Slots;auto& s=slots_[i];
            if(!s.owner)continue;
            busy_=true;
            auto result=s.owner->advance(budget);
            if(result==Owner::Result::paused){busy_=false;return Tick::paused;}
            if(result!=Owner::Result::completed&&result!=Owner::Result::cancelled)std::terminate();
            s.owner.reset();++s.generation;
            busy_=false;
            return result==Owner::Result::cancelled?Tick::cancelled:Tick::completed;
        }
        return Tick::idle;
    }
};
}
