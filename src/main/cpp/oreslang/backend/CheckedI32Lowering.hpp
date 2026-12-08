#pragma once
// First-class checked i32 lowering primitive. Caller must supply typed SSA
// operands and a live insertion block; no source admission or implicit casts.
#include <stdexcept>
#include "oreslang/backend/LlvmCompat.hpp"
#include "llvm/IR/Function.h"
#include "llvm/IR/Constants.h"

namespace oreslang {
enum class CheckedI32Op { Add, Subtract, Multiply };

inline llvm::Value* emit_checked_i32(llvm::IRBuilder<>& b, llvm::Module& m,
                                    CheckedI32Op op, llvm::Value* lhs, llvm::Value* rhs) {
    auto* block = b.GetInsertBlock();
    auto* fn = block ? block->getParent() : nullptr;
    auto* i32 = llvm::Type::getInt32Ty(m.getContext());
    if (!fn || fn->getParent() != &m || native_block_has_terminator(block) ||
        b.GetInsertPoint() != block->end() || !lhs || !rhs ||
        lhs->getType() != i32 || rhs->getType() != i32)
        throw std::runtime_error("E_CHECKED_I32_LOWERING: requires live same-module i32 operands");
    llvm::Intrinsic::ID id;
    switch (op) {
        case CheckedI32Op::Add: id = llvm::Intrinsic::sadd_with_overflow; break;
        case CheckedI32Op::Subtract: id = llvm::Intrinsic::ssub_with_overflow; break;
        case CheckedI32Op::Multiply: id = llvm::Intrinsic::smul_with_overflow; break;
        default: throw std::runtime_error("E_CHECKED_I32_LOWERING: unknown operation");
    }
    auto* pair = b.CreateCall(native_intrinsic(m, id, {i32}), {lhs, rhs}, "i32.checked");
    auto* overflow = b.CreateExtractValue(pair, {1}, "i32.overflow");
    auto* bad = llvm::BasicBlock::Create(m.getContext(), "i32.trap", fn);
    auto* good = llvm::BasicBlock::Create(m.getContext(), "i32.valid", fn);
    b.CreateCondBr(overflow, bad, good);
    b.SetInsertPoint(bad);
    b.CreateCall(native_trap(m));
    b.CreateUnreachable();
    b.SetInsertPoint(good);
    // The checked result is exposed only at the successful insertion point.
    return b.CreateExtractValue(pair, {0}, "i32.result");
}

inline llvm::Value* emit_checked_i32_negate(llvm::IRBuilder<>& b, llvm::Module& m,
                                           llvm::Value* operand) {
    return emit_checked_i32(b, m, CheckedI32Op::Subtract,
        llvm::ConstantInt::get(llvm::Type::getInt32Ty(m.getContext()), 0), operand);
}
} // namespace oreslang
