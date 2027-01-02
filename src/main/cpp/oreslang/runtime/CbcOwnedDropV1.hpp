#pragma once
#include "CbcCooperativeDropV1.hpp"
#include <memory>
#include <type_traits>
namespace atto_cbc_v1 {
// Serialized homogeneous owning scope; T has a nonthrowing destructor.
// Failed admission leaves the caller's owners unchanged. On admission the
// scope becomes their sole owner, and even abandonment drains the saved plan.
// Destructors must not destroy/reenter the owning scope except via the
// observation, cancellation and guarded advancement API. No async callbacks.
template<class T, std::size_t N> class OwnedDrop final {
    static_assert(std::is_nothrow_destructible_v<T>);
    using Exec=CooperativeDrop<N>;
public:
    using Graph=typename Exec::Graph;
    using Mask=typename Exec::Mask;
    using Result=typename Exec::Result;
    using Owners=std::array<std::unique_ptr<T>,N>;
private:
    Owners owners_{};
    std::optional<Exec> exec_;
    static void release(void* p) noexcept {static_cast<std::unique_ptr<T>*>(p)->reset();}
public:
    OwnedDrop(const Graph& graph, Owners& incoming) noexcept {
        Mask live=0;
        for(unsigned i=0;i<N;++i)if(incoming[i])live|=Mask{1}<<i;
        if(!graph.plan(live))return;
        std::array<typename Exec::Action,N> actions{};
        for(unsigned i=0;i<N;++i)actions[i]={release,&owners_[i]};
        exec_.emplace(graph,live,actions);
        for(unsigned i=0;i<N;++i)owners_[i]=std::move(incoming[i]);
    }
    OwnedDrop(const OwnedDrop&)=delete;
    OwnedDrop& operator=(const OwnedDrop&)=delete;
    OwnedDrop(OwnedDrop&&)=delete;
    OwnedDrop& operator=(OwnedDrop&&)=delete;
    ~OwnedDrop() noexcept {
        if(exec_){
            // A dropped continuation must finish its obligations, not merely
            // destroy the storage array in its unrelated declaration order.
            (void)exec_->request_cancel();
            (void)exec_->advance(N);
        }
    }
    [[nodiscard]] bool valid() const noexcept {return exec_.has_value();}
    [[nodiscard]] Mask remaining() const noexcept {return exec_?exec_->remaining():0;}
    [[nodiscard]] bool request_cancel() noexcept {return exec_&&exec_->request_cancel();}
    [[nodiscard]] Result advance(std::size_t budget) noexcept {return exec_?exec_->advance(budget):Result::rejected;}
};
}
