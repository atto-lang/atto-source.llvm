#pragma once
// Frees the records (Option, Result and class values) that each round of a loop
// made, so a loop may create any number of them. NativeRecordRegion.c otherwise
// keeps every record until main returns, and it holds at most 65,536.
//
// This works on the finished module. The handles are i64 values, so a handle
// made in a round can outlive it only through memory, or through a phi of the
// loop header. A loop is changed only if every such place is known:
//   - A stack slot that always holds a handle. The runtime keeps that record
//     and the slot gets its new handle.
//   - Nothing else. If the round puts a handle in an array, an object behind a
//     pointer, an older record, or passes one to an unknown function, the loop
//     stays as it was and the runtime stops the program at the limit.
#include <cstdint>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/ADT/APInt.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "oreslang/backend/LlvmCompat.hpp"

namespace oreslang::native_record_rounds_v1 {

// What only the source types tell: everything else follows from the calls.
struct Facts {
    // Parameters and array elements that are handles, and pointers to one.
    std::unordered_set<const llvm::Value*> handles, handle_pointers;
    std::set<std::pair<std::uint64_t, std::uint64_t>> handle_fields; // schema, field
};

class Pass {
public:
    Pass(llvm::Module& module, const Facts& facts)
        : module_(module), facts_(facts), i64_(llvm::Type::getInt64Ty(module.getContext())) {}

    void run() {
        if (!creates_records()) return;
        infer();
        summarize();
        for (auto& function : module_)
            if (!function.isDeclaration()) release_rounds(function);
    }

private:
    // What an i64 may be. Zero means only the null handle or nothing known yet.
    enum : unsigned { Handle = 1, Other = 2, Either = Handle | Other };
    struct Cell {
        const llvm::AllocaInst* slot = nullptr;
        std::int64_t offset = 0;
        bool operator<(const Cell& b) const {
            return slot != b.slot ? std::less<const llvm::AllocaInst*>()(slot, b.slot) : offset < b.offset;
        }
    };
    struct Effects { bool creates = false, nests = false, escapes = false; };
    enum class Callee { Guest, NewRecord, PackSum, TakeSum, GetField, SetField, Array, Harmless, Unknown };

    bool creates_records() const {
        for (const char* name : {"ores_record_new", "ores_record_new_mutable", "ores_owned_sum_pack"})
            if (const auto* f = module_.getFunction(name); f && !f->use_empty()) return true;
        return false;
    }
    static Callee classify(const llvm::CallBase& call) {
        const auto* f = call.getCalledFunction();
        if (!f || !llvm::isa<llvm::CallInst>(call)) return Callee::Unknown;
        if (!f->isDeclaration()) return Callee::Guest;
        const auto name = f->getName();
        const auto starts = [&](const char* prefix) { return name.find(prefix) == 0; };
        if (name == "ores_record_new" || name == "ores_record_new_mutable") return Callee::NewRecord;
        if (name == "ores_owned_sum_pack") return Callee::PackSum;
        if (name == "ores_owned_sum_take") return Callee::TakeSum;
        if (name == "ores_record_get") return Callee::GetField;
        if (name == "ores_record_set") return Callee::SetField;
        if (starts("oreslang_int_array_")) return Callee::Array;
        if (f->isIntrinsic())
            return llvm::isa<llvm::MemIntrinsic>(call) ? Callee::Unknown : Callee::Harmless;
        if (name == "ores_record_check" || name == "ores_record_check_shape" || name == "ores_owned_sum_drop" ||
                name == "abort" || name == "write" || name == "printf" || starts("ores_string_") ||
                starts("atto_string_") || starts("oreslang_owned_i64_region_"))
            return Callee::Harmless;
        return Callee::Unknown;
    }
    // The i64 stack slot behind a pointer, or none if the offset is not fixed.
    Cell cell_of(const llvm::Value* pointer) const {
        const auto& layout = module_.getDataLayout();
        llvm::APInt offset(layout.getIndexTypeSizeInBits(pointer->getType()), 0);
        const auto* base = pointer->stripAndAccumulateConstantOffsets(layout, offset, true);
        const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(base);
        if (!slot || offset.isNegative() || offset.urem(8) != 0) return {};
        return {slot, offset.getSExtValue()};
    }

    unsigned kind(const llvm::Value* value) const {
        if (value->getType() != i64_) return 0;
        if (const auto* number = llvm::dyn_cast<llvm::ConstantInt>(value)) return number->isZero() ? 0 : Other;
        if (llvm::isa<llvm::Constant>(value)) return Either;
        const auto found = kinds_.find(value);
        return found == kinds_.end() ? 0 : found->second;
    }
    bool may_be_handle(const llvm::Value* value) const { return kind(value) & Handle; }
    template <typename Map, typename Key>
    void join(Map& map, const Key& key, unsigned add) {
        auto& known = map[key];
        if ((known | add) != known) { known |= add; changed_ = true; }
    }

    unsigned call_kind(const llvm::CallBase& call) {
        switch (classify(call)) {
            case Callee::NewRecord: case Callee::PackSum: return Handle;
            case Callee::Guest: return returns_[call.getCalledFunction()];
            case Callee::GetField: {
                const auto* schema = llvm::dyn_cast<llvm::ConstantInt>(call.getArgOperand(1));
                const auto* field = llvm::dyn_cast<llvm::ConstantInt>(call.getArgOperand(2));
                if (!schema || !field) return Either;
                return facts_.handle_fields.count({schema->getZExtValue(), field->getZExtValue()}) ? Handle : Other;
            }
            case Callee::Array: return facts_.handles.count(&call) ? Handle : handles_in_arrays_ ? Either : Other;
            case Callee::Unknown: return Either;
            default: return Other;
        }
    }
    void visit(const llvm::Instruction& at) {
        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&at)) {
            const auto stored = kind(store->getValueOperand());
            if (!stored) return;
            const auto cell = cell_of(store->getPointerOperand());
            if (cell.slot) join(cells_, cell, stored);
            if ((stored & Handle) && !(cell.slot && only_direct_uses(cell.slot))) set(handles_in_memory_);
            return;
        }
        if (const auto* ret = llvm::dyn_cast<llvm::ReturnInst>(&at)) {
            if (const auto* value = ret->getReturnValue()) join(returns_, at.getFunction(), kind(value));
            return;
        }
        if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&at)) {
            const auto target = classify(*call);
            for (const auto& operand : call->args()) {
                const auto* argument = operand.get();
                if (target == Callee::Guest) {
                    const auto index = call->getArgOperandNo(&operand);
                    if (index < call->getCalledFunction()->arg_size())
                        join(kinds_, static_cast<const llvm::Value*>(call->getCalledFunction()->getArg(index)), kind(argument));
                } else if (target == Callee::Array && may_be_handle(argument)) set(handles_in_arrays_);
            }
            if (at.getType() == i64_) join(kinds_, static_cast<const llvm::Value*>(&at), call_kind(*call));
            return;
        }
        if (at.getType() != i64_) return;
        unsigned result = Other;
        if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(&at)) {
            result = 0;
            for (const auto& incoming : phi->incoming_values()) result |= kind(incoming.get());
        } else if (const auto* select = llvm::dyn_cast<llvm::SelectInst>(&at)) {
            result = kind(select->getTrueValue()) | kind(select->getFalseValue());
        } else if (llvm::isa<llvm::FreezeInst>(at)) {
            result = kind(at.getOperand(0));
        } else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&at)) {
            const auto cell = cell_of(load->getPointerOperand());
            if (cell.slot) result = cells_[cell];
            else if (facts_.handle_pointers.count(load->getPointerOperand())) result = Handle;
            else result = handles_in_memory_ ? Either : Other;
        }
        join(kinds_, static_cast<const llvm::Value*>(&at), result);
    }
    // False if other code may reach the slot through a pointer.
    bool only_direct_uses(const llvm::AllocaInst* slot) {
        const auto known = direct_.find(slot);
        if (known != direct_.end()) return known->second;
        bool direct = true;
        std::vector<const llvm::Value*> pointers{slot};
        while (!pointers.empty() && direct) {
            const auto* pointer = pointers.back();
            pointers.pop_back();
            for (const auto* user : pointer->users()) {
                if (llvm::isa<llvm::GetElementPtrInst>(user) || llvm::isa<llvm::BitCastInst>(user)) pointers.push_back(user);
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) direct &= store->getPointerOperand() == pointer;
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user)) {
                    const auto target = classify(*call);
                    direct &= target == Callee::NewRecord || target == Callee::Harmless;
                } else direct &= llvm::isa<llvm::LoadInst>(user);
                if (llvm::isa<llvm::GetElementPtrInst>(user) || llvm::isa<llvm::LoadInst>(user) || llvm::isa<llvm::StoreInst>(user))
                    direct &= cell_of(llvm::isa<llvm::GetElementPtrInst>(user) ? static_cast<const llvm::Value*>(user) : pointer).slot != nullptr;
            }
        }
        return direct_[slot] = direct;
    }
    void set(bool& flag) { if (!flag) flag = changed_ = true; }
    bool holds_handle(const llvm::AllocaInst* slot) const {
        for (auto it = cells_.lower_bound({slot, 0}); it != cells_.end() && it->first.slot == slot; ++it)
            if (it->second & Handle) return true;
        return false;
    }
    void infer() {
        for (const auto* handle : facts_.handles) kinds_[handle] = Handle;
        for (const auto& function : module_)
            if (!function.hasLocalLinkage())
                for (const auto& argument : function.args())
                    if (argument.getType() == i64_ && !facts_.handles.count(&argument)) kinds_[&argument] = Other;
        for (;;) {
            do {
                changed_ = false;
                for (const auto& function : module_)
                    for (const auto& at : llvm::instructions(function)) visit(at);
            } while (changed_);
            // Nothing in the module says what these are, for instance a slot
            // that only the runtime writes.
            for (const auto& function : module_)
                for (const auto& at : llvm::instructions(function))
                    if (at.getType() == i64_ && llvm::isa<llvm::LoadInst>(at) && !kind(&at))
                        join(kinds_, static_cast<const llvm::Value*>(&at), Other);
            if (!changed_) return;
        }
    }

    bool has_handle_field(std::uint64_t schema) const {
        const auto first = facts_.handle_fields.lower_bound({schema, 0});
        return first != facts_.handle_fields.end() && first->first == schema;
    }
    void add_effects(const llvm::Instruction& at, Effects& into) const {
        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&at)) {
            if (may_be_handle(store->getValueOperand()) && !cell_of(store->getPointerOperand()).slot) into.escapes = true;
            return;
        }
        const auto* call = llvm::dyn_cast<llvm::CallBase>(&at);
        if (!call) {
            if (llvm::isa<llvm::AtomicRMWInst>(at) || llvm::isa<llvm::AtomicCmpXchgInst>(at) ||
                    llvm::isa<llvm::InsertValueInst>(at) || llvm::isa<llvm::IntToPtrInst>(at))
                for (const auto& operand : at.operands()) if (may_be_handle(operand.get())) into.escapes = true;
            return;
        }
        switch (classify(*call)) {
            case Callee::Guest: {
                const auto found = effects_.find(call->getCalledFunction());
                if (found == effects_.end()) return;
                into.creates |= found->second.creates;
                into.nests |= found->second.nests;
                into.escapes |= found->second.escapes;
                return;
            }
            case Callee::NewRecord: case Callee::PackSum: {
                into.creates = true;
                const auto* fields = call->getArgOperand(classify(*call) == Callee::NewRecord ? 2 : 5);
                const auto cell = cell_of(fields);
                if (cell.slot ? holds_handle(cell.slot) : handles_in_memory_) into.nests = true;
                return;
            }
            // Writes the fields of a class value through a pointer.
            case Callee::TakeSum: {
                const auto* schema = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(4));
                if (!schema || has_handle_field(schema->getZExtValue())) into.escapes = true;
                return;
            }
            case Callee::SetField: if (may_be_handle(call->getArgOperand(3))) into.escapes = true; return;
            case Callee::Array:
                for (const auto& argument : call->args()) if (may_be_handle(argument.get())) into.escapes = true;
                return;
            case Callee::Unknown: into.escapes = true; return;
            case Callee::GetField: case Callee::Harmless: return;
        }
    }
    void summarize() {
        for (bool again = true; again;) {
            again = false;
            for (const auto& function : module_) {
                if (function.isDeclaration()) continue;
                Effects now;
                for (const auto& at : llvm::instructions(function)) add_effects(at, now);
                auto& known = effects_[&function];
                if (now.creates != known.creates || now.nests != known.nests || now.escapes != known.escapes) {
                    known = now;
                    again = true;
                }
            }
        }
    }

    struct Plan {
        llvm::BasicBlock* before;
        llvm::BasicBlock* header;
        std::vector<llvm::BasicBlock*> latches;
        std::vector<Cell> kept;
    };
    // The fields of the next record, written in full before each call. Handles
    // from an earlier round are never read from there.
    bool only_builds_records(const llvm::AllocaInst* slot, const llvm::DominatorTree& dominators,
                             const llvm::LoopInfo& loops) const {
        std::vector<const llvm::Value*> pointers{slot};
        std::vector<const llvm::StoreInst*> stores;
        std::vector<const llvm::CallBase*> calls;
        while (!pointers.empty()) {
            const auto* pointer = pointers.back();
            pointers.pop_back();
            for (const auto* user : pointer->users()) {
                if (llvm::isa<llvm::GetElementPtrInst>(user) || llvm::isa<llvm::BitCastInst>(user)) pointers.push_back(user);
                else if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(user); store && store->getPointerOperand() == pointer)
                    stores.push_back(store);
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user); call && classify(*call) == Callee::NewRecord)
                    calls.push_back(call);
                else return false;
            }
        }
        for (const auto* call : calls) {
            const auto* loop = loops.getLoopFor(call->getParent());
            for (auto it = cells_.lower_bound({slot, 0}); it != cells_.end() && it->first.slot == slot; ++it) {
                if (!(it->second & Handle)) continue;
                bool fresh = false;
                for (const auto* store : stores)
                    fresh |= cell_of(store->getPointerOperand()).offset == it->first.offset &&
                        dominators.dominates(store, call) && (!loop || loop->contains(store->getParent()));
                if (!fresh) return false;
            }
        }
        return true;
    }
    static bool starts_in(const llvm::AllocaInst* slot, const llvm::Loop& loop) {
        for (const auto* user : slot->users())
            if (const auto* mark = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                    mark && mark->getIntrinsicID() == llvm::Intrinsic::lifetime_start && loop.contains(mark->getParent()))
                return true;
        return false;
    }
    bool plan_loop(llvm::Loop& loop, const llvm::DominatorTree& dominators, const llvm::LoopInfo& loops, Plan& plan) const {
        Effects effects;
        std::set<Cell> seen;
        std::vector<Cell> written; // in program order, so the output is the same each time
        for (const auto* block : loop.blocks())
            for (const auto& at : *block) {
                add_effects(at, effects);
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(&at);
                if (!store || !may_be_handle(store->getValueOperand())) continue;
                const auto cell = cell_of(store->getPointerOperand());
                if (seen.insert(cell).second) written.push_back(cell);
            }
        plan.before = loop.getLoopPredecessor();
        plan.header = loop.getHeader();
        if (!effects.creates || effects.escapes || !plan.before) return false;
        for (const auto& phi : plan.header->phis()) if (may_be_handle(&phi)) return false;
        for (const auto& cell : written) {
            // A slot that begins in the round ends with it.
            if (loop.contains(cell.slot->getParent()) || starts_in(cell.slot, loop) ||
                    only_builds_records(cell.slot, dominators, loops)) continue;
            if (cells_.at(cell) != Handle || !dominators.dominates(cell.slot->getParent(), plan.header)) return false;
            plan.kept.push_back(cell);
        }
        // Moving a record would leave the handle inside another one behind.
        if (effects.nests && !plan.kept.empty()) return false;
        llvm::SmallVector<llvm::BasicBlock*, 4> latches;
        loop.getLoopLatches(latches);
        plan.latches.assign(latches.begin(), latches.end());
        for (const auto* latch : plan.latches) {
            const auto* jump = latch->getTerminator();
            unsigned ways = 0;
            for (unsigned i = 0; i < jump->getNumSuccessors(); ++i) ways += jump->getSuccessor(i) == plan.header;
            if (ways != 1) return false;
        }
        return true;
    }

    void release_rounds(llvm::Function& function) {
        std::vector<Plan> plans;
        {
            llvm::DominatorTree dominators(function);
            llvm::LoopInfo loops(dominators);
            for (auto* loop : loops.getLoopsInPreorder()) {
                Plan plan;
                if (plan_loop(*loop, dominators, loops, plan)) plans.push_back(std::move(plan));
            }
        }
        for (const auto& plan : plans) apply(function, plan);
    }
    llvm::Value* address(llvm::IRBuilder<>& builder, const Cell& cell) const {
        auto* base = builder.CreatePointerCast(const_cast<llvm::AllocaInst*>(cell.slot),
            native_pointer_type(module_.getContext(), i64_));
        return cell.offset ? builder.CreateGEP(i64_, base, llvm::ConstantInt::get(i64_, cell.offset / 8)) : base;
    }
    // A kept slot must hold something before the first round writes it.
    void clear_first(const Cell& cell) {
        if (!cleared_.insert(cell).second) return;
        std::vector<llvm::Instruction*> starts;
        for (const auto* user : cell.slot->users())
            if (const auto* mark = llvm::dyn_cast<llvm::IntrinsicInst>(user);
                    mark && mark->getIntrinsicID() == llvm::Intrinsic::lifetime_start)
                starts.push_back(const_cast<llvm::IntrinsicInst*>(mark));
        if (starts.empty()) starts.push_back(const_cast<llvm::AllocaInst*>(cell.slot));
        for (auto* start : starts) {
            llvm::IRBuilder<> builder(start->getNextNode());
            builder.CreateStore(llvm::ConstantInt::get(i64_, 0), address(builder, cell));
        }
    }
    void apply(llvm::Function& function, const Plan& plan) {
        auto& context = module_.getContext();
        auto* pointer = native_pointer_type(context, i64_);
        auto begin = module_.getOrInsertFunction("ores_record_round_begin", llvm::FunctionType::get(i64_, {}, false));
        auto end = module_.getOrInsertFunction("ores_record_round_end",
            llvm::FunctionType::get(llvm::Type::getInt32Ty(context), {i64_, pointer, i64_}, false));
        for (const auto& cell : plan.kept) clear_first(cell);
        auto* mark = llvm::IRBuilder<>(plan.before->getTerminator()).CreateCall(begin, {}, "record.round");
        auto* count = llvm::ConstantInt::get(i64_, plan.kept.size());
        llvm::Value* kept = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(pointer));
        if (!plan.kept.empty()) {
            auto& entry = function.getEntryBlock();
            kept = llvm::IRBuilder<>(&entry, entry.begin()).CreateAlloca(i64_, count, "record.round.kept");
        }
        for (auto* latch : plan.latches) {
            auto* jump = latch->getTerminator();
            if (jump->getNumSuccessors() != 1) {
                // Only the way back to the header ends a round.
                auto* again = llvm::BasicBlock::Create(context, "record.round.end", &function);
                jump->replaceSuccessorWith(plan.header, again);
                plan.header->replacePhiUsesWith(latch, again);
                jump = llvm::IRBuilder<>(again).CreateBr(plan.header);
            }
            llvm::IRBuilder<> builder(jump);
            const auto place = [&](std::size_t i) { return builder.CreateGEP(i64_, kept, llvm::ConstantInt::get(i64_, i)); };
            for (std::size_t i = 0; i < plan.kept.size(); ++i)
                builder.CreateStore(builder.CreateLoad(i64_, address(builder, plan.kept[i])), place(i));
            builder.CreateCall(end, {mark, kept, count});
            for (std::size_t i = 0; i < plan.kept.size(); ++i)
                builder.CreateStore(builder.CreateLoad(i64_, place(i)), address(builder, plan.kept[i]));
        }
    }

    llvm::Module& module_;
    const Facts& facts_;
    llvm::Type* i64_;
    std::unordered_map<const llvm::Value*, unsigned> kinds_;
    std::unordered_map<const llvm::Function*, unsigned> returns_;
    std::unordered_map<const llvm::Function*, Effects> effects_;
    std::unordered_map<const llvm::AllocaInst*, bool> direct_;
    std::map<Cell, unsigned> cells_;
    std::set<Cell> cleared_;
    bool changed_ = false, handles_in_memory_ = false, handles_in_arrays_ = false;
};

inline void release(llvm::Module& module, const Facts& facts) { Pass(module, facts).run(); }

} // namespace oreslang::native_record_rounds_v1
