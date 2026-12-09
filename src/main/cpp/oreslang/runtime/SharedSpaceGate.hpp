#pragma once
#include "SingleSpaceGate.hpp"
#include <memory>
#include <utility>

namespace oreslang::runtime {
// Trusted host composition only. Create one root for a proven alias-closed
// space, then distribute copies to every scheduler accessing that space.
// This type cannot discover pointer aliases or validate distinct roots.
class SharedSpaceGate final {
    const std::shared_ptr<SingleSpaceGate> gate_;
    explicit SharedSpaceGate(std::shared_ptr<SingleSpaceGate> gate)
        :gate_(std::move(gate)){}
public:
    using Result=SingleSpaceGate::Result;
    static SharedSpaceGate create_root_on_owner(){
        return SharedSpaceGate(std::make_shared<SingleSpaceGate>());
    }
    SharedSpaceGate(const SharedSpaceGate&)=default;
    SharedSpaceGate& operator=(const SharedSpaceGate&)=delete;
    bool same_space(const SharedSpaceGate& other) const noexcept {
        return gate_.get()==other.gate_.get();
    }
    template<class F> Result try_run(F&& f) const {
        // Retain the physical gate even if a callback drops the last handle.
        auto hold=gate_;
        return hold->try_run(std::forward<F>(f));
    }
    void seal() const noexcept { gate_->seal(); }
    bool retired() const noexcept { return gate_->retired(); }
};
} // namespace oreslang::runtime
