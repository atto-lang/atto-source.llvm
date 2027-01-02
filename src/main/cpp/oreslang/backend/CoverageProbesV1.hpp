#pragma once

// Coverage counters in LLVM IR: one exported array and, per site, four
// instructions in the block that reaches it. No call, branch or allocation.
#include "oreslang/frontend/Parser.hpp"

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"

namespace oreslang {
struct CoverageLowering {
    std::uint32_t counters = 0;
    std::string plain; // out: the module printed again without its counters
};
} // namespace oreslang

namespace oreslang::coverage_v1 {

inline constexpr const char* kCounters = "atto_cov_counters_v1";

class Probes {
public:
    // Zero counters emits the ordinary program, for comparison.
    Probes(llvm::Module& module, std::uint32_t count) : placed_(count) {
        if (!count) return;
        auto* type = llvm::ArrayType::get(llvm::Type::getInt64Ty(module.getContext()), count);
        counters_ = new llvm::GlobalVariable(module, type, false, llvm::GlobalValue::ExternalLinkage,
                                             llvm::ConstantAggregateZero::get(type), kCounters);
        counters_->setAlignment(llvm::Align(8));
    }

    // Atomic, and stops at UINT32_MAX. Threads that reach the limit together
    // can pass it by at most one each.
    void count(llvm::IRBuilder<>& builder, std::uint32_t site) {
        if (site == kNoCoverageSite || !counters_) return;
        placed_.at(site) = true;
        auto* i64 = builder.getInt64Ty();
        auto* slot = llvm::ConstantExpr::getInBoundsGetElementPtr(
            counters_->getValueType(), counters_,
            llvm::ArrayRef<llvm::Constant*>{builder.getInt64(0), builder.getInt64(site)});
        auto* seen = builder.CreateLoad(i64, slot);
        seen->setAtomic(llvm::AtomicOrdering::Monotonic);
        seen->setAlignment(llvm::Align(8));
        auto* below = builder.CreateICmpULT(seen, builder.getInt64(UINT32_MAX));
        auto* step = builder.CreateZExt(below, i64);
        auto* added = builder.CreateAtomicRMW(llvm::AtomicRMWInst::Add, slot, step,
                                              llvm::MaybeAlign(8), llvm::AtomicOrdering::Monotonic);
        for (auto* value : {static_cast<llvm::Value*>(seen), below, step,
                            static_cast<llvm::Value*>(added)})
            probes_.push_back(llvm::cast<llvm::Instruction>(value));
    }

    // Code after a statement that never falls through is not emitted. Its sites
    // stay in the map and always read zero, as in the other backends.
    void unreached(std::uint32_t site) {
        if (site != kNoCoverageSite && counters_) placed_.at(site) = true;
    }
    void unreached(const Statement& stmt) {
        for (const auto site : {stmt.coverage_site, stmt.coverage_then, stmt.coverage_else})
            unreached(site);
        if (stmt.branch_local) unreached(stmt.branch_local->coverage_site);
        for (const auto& inner : stmt.then_statements) unreached(inner);
        for (const auto& inner : stmt.else_statements) unreached(inner);
    }
    // `first` and everything after it in its block.
    void unreached(const std::vector<Statement>& block, const Statement& first) {
        for (auto i = static_cast<std::size_t>(&first - block.data()); i < block.size(); ++i)
            unreached(block[i]);
    }

    bool owns(const llvm::Instruction& instruction) const {
        return std::find(probes_.begin(), probes_.end(), &instruction) != probes_.end();
    }

    // A site nobody counts would read as "never ran".
    void require_all() const {
        if (std::find(placed_.begin(), placed_.end(), false) != placed_.end())
            throw std::runtime_error("E_COVERAGE_INVENTORY: a site has no counter (compiler bug)");
    }

    void remove() {
        for (auto it = probes_.rbegin(); it != probes_.rend(); ++it) (*it)->eraseFromParent();
        probes_.clear();
        if (counters_) { counters_->removeDeadConstantUsers(); counters_->eraseFromParent(); }
        counters_ = nullptr;
    }

private:
    llvm::GlobalVariable* counters_ = nullptr;
    std::vector<llvm::Instruction*> probes_;
    std::vector<bool> placed_;
};

} // namespace oreslang::coverage_v1
