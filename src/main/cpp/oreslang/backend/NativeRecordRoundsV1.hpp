#pragma once
// Frees the records (Option, Result and class values) and the strings that each
// round of a loop made, so a loop may create any number of them. Otherwise
// NativeRecordRegion.c and NativeStringRegion.c keep them until main returns,
// and each holds at most 65,536.
//
// This works on the finished module. The handles are i64 values, so a handle
// made in a round can outlive it only through memory, or through a phi of the
// loop header. A loop is changed only if every such place is known:
//   - A stack slot that always holds a handle. The runtime keeps that record
//     and the slot gets its new handle.
//   - Nothing else. If the round puts a handle in an array, an object behind a
//     pointer, an older record, or passes one to an unknown function, the loop
//     stays as it was and the runtime stops the program at the limit.
// Records and strings are decided apart. A string that the round puts in a
// record goes only if the loop frees all its records: then none is read later.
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
    // The same for strings.
    std::unordered_set<const llvm::Value*> texts, text_pointers;
    std::set<std::pair<std::uint64_t, std::uint64_t>> text_fields;
    // With console output, evaluating a literal again makes no new string.
    bool literals_are_shared = false;
};

class Pass {
public:
    Pass(llvm::Module& module, const Facts& facts)
        : module_(module), facts_(facts), i64_(llvm::Type::getInt64Ty(module.getContext())) {}

    void run() {
        if (!creates_values()) return;
        infer();
        summarize();
        for (auto& function : module_)
            if (!function.isDeclaration()) release_rounds(function);
    }

private:
    // What an i64 may be. Zero means only the null handle or nothing known yet.
    enum : unsigned { Handle = 1, Other = 2, Text = 4, Either = Handle | Other | Text };
    struct Cell {
        const llvm::AllocaInst* slot = nullptr;
        std::int64_t offset = 0;
        bool operator<(const Cell& b) const {
            return slot != b.slot ? std::less<const llvm::AllocaInst*>()(slot, b.slot) : offset < b.offset;
        }
    };
    struct Effects {
        bool creates = false, nests = false, escapes = false;
        bool makes_text = false, text_in_records = false, text_escapes = false;
        bool join(const Effects& b) {
            const auto before = *this;
            creates |= b.creates; nests |= b.nests; escapes |= b.escapes;
            makes_text |= b.makes_text; text_in_records |= b.text_in_records; text_escapes |= b.text_escapes;
            return creates != before.creates || nests != before.nests || escapes != before.escapes ||
                makes_text != before.makes_text || text_in_records != before.text_in_records ||
                text_escapes != before.text_escapes;
        }
    };
    enum class Callee {
        Guest, NewRecord, PackSum, TakeSum, GetField, SetField, Array, NewText, SharedText, PrintText, SplitText,
        Harmless, Unknown
    };

    bool creates_values() const {
        for (const auto& function : module_)
            for (const auto& at : llvm::instructions(function))
                if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&at)) {
                    const auto target = classify(*call);
                    if (target == Callee::NewRecord || target == Callee::PackSum || target == Callee::NewText ||
                            (target == Callee::SharedText && !facts_.literals_are_shared)) return true;
                }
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
        if (name == "ores_string_concat" || name == "ores_string_replace_literal" || name == "ores_string_from_i64" ||
                name == "atto_string_from_double" || name == "ores_string_literal") return Callee::NewText;
        if (name == "ores_string_static_literal" || name == "ores_string_from_bool") return Callee::SharedText;
        if (name == "ores_string_print_values" || name == "ores_string_print_record") return Callee::PrintText;
        if (name == "ores_string_split_literal") return Callee::SplitText;
        if (f->isIntrinsic())
            return llvm::isa<llvm::MemIntrinsic>(call) ? Callee::Unknown : Callee::Harmless;
        if (name == "ores_record_check" || name == "ores_record_check_shape" || name == "ores_owned_sum_drop" ||
                name == "abort" || name == "write" || name == "printf" || name == "atto_string_add_codepoints" ||
                name == "ores_string_equal" || name == "ores_string_scalar_length" || name == "ores_string_starts_with" ||
                name == "ores_string_contains_literal" || starts("ores_string_print") ||
                name == "ores_string_report_uncaught" || name == "ores_string_panic_flush" ||
                starts("ores_string_region_") || starts("oreslang_owned_i64_region_"))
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
    bool may_be_text(const llvm::Value* value) const { return kind(value) & Text; }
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
                const std::pair<std::uint64_t, std::uint64_t> at{schema->getZExtValue(), field->getZExtValue()};
                return facts_.handle_fields.count(at) ? Handle : facts_.text_fields.count(at) ? Text : Other;
            }
            case Callee::Array:
                if (facts_.handles.count(&call)) return Handle;
                if (facts_.texts.count(&call)) return Text;
                return Other | (handles_in_arrays_ ? Handle : 0u) | (text_in_arrays_ ? Text : 0u);
            case Callee::NewText: case Callee::SharedText: return Text;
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
            if (!(stored & (Handle | Text)) || (cell.slot && only_direct_uses(cell.slot))) return;
            if (stored & Handle) set(handles_in_memory_);
            if (stored & Text) set(text_in_memory_);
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
                } else if (target == Callee::Array) {
                    if (may_be_handle(argument)) set(handles_in_arrays_);
                    if (may_be_text(argument) || points_to_text(argument)) set(text_in_arrays_);
                }
            }
            if (target == Callee::SplitText || target == Callee::Unknown) set(text_in_arrays_);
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
            else if (facts_.text_pointers.count(load->getPointerOperand())) result = Text;
            else result = Other | (handles_in_memory_ ? Handle : 0u) | (text_in_memory_ ? Text : 0u);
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
                    direct &= target == Callee::NewRecord || target == Callee::PrintText || target == Callee::Harmless;
                } else direct &= llvm::isa<llvm::LoadInst>(user);
                if (llvm::isa<llvm::GetElementPtrInst>(user) || llvm::isa<llvm::LoadInst>(user) || llvm::isa<llvm::StoreInst>(user))
                    direct &= cell_of(llvm::isa<llvm::GetElementPtrInst>(user) ? static_cast<const llvm::Value*>(user) : pointer).slot != nullptr;
            }
        }
        return direct_[slot] = direct;
    }
    void set(bool& flag) { if (!flag) flag = changed_ = true; }
    bool holds(const llvm::AllocaInst* slot, unsigned what) const {
        for (auto it = cells_.lower_bound({slot, 0}); it != cells_.end() && it->first.slot == slot; ++it)
            if (it->second & what) return true;
        return false;
    }
    bool points_to_text(const llvm::Value* value) const {
        if (!value->getType()->isPointerTy()) return false;
        const auto* slot = llvm::dyn_cast<llvm::AllocaInst>(value->stripInBoundsOffsets());
        return slot && holds(slot, Text);
    }
    void infer() {
        for (const auto* handle : facts_.handles) kinds_[handle] = Handle;
        for (const auto* text : facts_.texts) kinds_[text] = Text;
        for (const auto& function : module_)
            if (!function.hasLocalLinkage())
                for (const auto& argument : function.args())
                    if (argument.getType() == i64_ && !facts_.handles.count(&argument) && !facts_.texts.count(&argument))
                        kinds_[&argument] = Other;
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

    static bool has_field(const std::set<std::pair<std::uint64_t, std::uint64_t>>& fields, std::uint64_t schema) {
        const auto first = fields.lower_bound({schema, 0});
        return first != fields.end() && first->first == schema;
    }
    void add_effects(const llvm::Instruction& at, Effects& into) const {
        if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&at)) {
            if (cell_of(store->getPointerOperand()).slot) return;
            into.escapes |= may_be_handle(store->getValueOperand());
            into.text_escapes |= may_be_text(store->getValueOperand());
            return;
        }
        const auto* call = llvm::dyn_cast<llvm::CallBase>(&at);
        if (!call) {
            if (llvm::isa<llvm::AtomicRMWInst>(at) || llvm::isa<llvm::AtomicCmpXchgInst>(at) ||
                    llvm::isa<llvm::InsertValueInst>(at) || llvm::isa<llvm::IntToPtrInst>(at))
                for (const auto& operand : at.operands()) {
                    into.escapes |= may_be_handle(operand.get());
                    into.text_escapes |= may_be_text(operand.get());
                }
            return;
        }
        switch (classify(*call)) {
            case Callee::Guest: {
                const auto found = effects_.find(call->getCalledFunction());
                if (found == effects_.end()) return;
                into.join(found->second);
                return;
            }
            case Callee::NewRecord: case Callee::PackSum: {
                into.creates = true;
                const auto* fields = call->getArgOperand(classify(*call) == Callee::NewRecord ? 2 : 5);
                const auto cell = cell_of(fields);
                if (cell.slot ? holds(cell.slot, Handle) : handles_in_memory_) into.nests = true;
                if (cell.slot ? holds(cell.slot, Text) : text_in_memory_) into.text_in_records = true;
                return;
            }
            // Writes the fields of a class value through a pointer.
            case Callee::TakeSum: {
                const auto* schema = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(4));
                if (!schema || has_field(facts_.handle_fields, schema->getZExtValue())) into.escapes = true;
                if (!schema || has_field(facts_.text_fields, schema->getZExtValue())) into.text_escapes = true;
                return;
            }
            case Callee::SetField: // perhaps of a record that is older than the round
                into.escapes |= may_be_handle(call->getArgOperand(3));
                into.text_escapes |= may_be_text(call->getArgOperand(3));
                return;
            case Callee::Array:
                for (const auto& argument : call->args()) {
                    into.escapes |= may_be_handle(argument.get());
                    into.text_escapes |= may_be_text(argument.get()) || points_to_text(argument.get());
                }
                return;
            case Callee::NewText: into.makes_text = true; return;
            case Callee::SharedText: into.makes_text |= !facts_.literals_are_shared; return;
            case Callee::SplitText: into.makes_text = into.text_escapes = true; return;
            case Callee::Unknown: into.escapes = into.text_escapes = true; return;
            case Callee::GetField: case Callee::PrintText: case Callee::Harmless: return;
        }
    }
    void summarize() {
        for (bool again = true; again;) {
            again = false;
            for (const auto& function : module_) {
                if (function.isDeclaration()) continue;
                Effects now;
                for (const auto& at : llvm::instructions(function)) add_effects(at, now);
                again |= effects_[&function].join(now);
            }
        }
    }

    struct Plan {
        llvm::BasicBlock* before;
        llvm::BasicBlock* header;
        std::vector<llvm::BasicBlock*> latches;
        bool records = false, text = false;
        std::vector<Cell> kept_records, kept_text;
    };
    // The fields of the next record or print, written in full before each call.
    // Handles from an earlier round are never read from there.
    bool only_passes_on(const llvm::AllocaInst* slot, unsigned what, const llvm::DominatorTree& dominators,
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
                else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(user); call && (classify(*call) == Callee::NewRecord || classify(*call) == Callee::PrintText))
                    calls.push_back(call);
                else return false;
            }
        }
        for (const auto* call : calls) {
            const auto* loop = loops.getLoopFor(call->getParent());
            for (auto it = cells_.lower_bound({slot, 0}); it != cells_.end() && it->first.slot == slot; ++it) {
                if (!(it->second & what)) continue;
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
    // The slots that keep a handle of one kind after the round, or false if one
    // of them is not known well enough.
    bool keep(unsigned what, const std::vector<std::pair<Cell, unsigned>>& written, const llvm::Loop& loop,
              const llvm::DominatorTree& dominators, const llvm::LoopInfo& loops, std::vector<Cell>& kept) const {
        for (const auto& phi : loop.getHeader()->phis()) if (kind(&phi) & what) return false;
        for (const auto& [cell, stored] : written) {
            // A slot that begins in the round ends with it.
            if (!(stored & what) || loop.contains(cell.slot->getParent()) || starts_in(cell.slot, loop) ||
                    only_passes_on(cell.slot, what, dominators, loops)) continue;
            if (cells_.at(cell) != what || !dominators.dominates(cell.slot->getParent(), loop.getHeader())) return false;
            kept.push_back(cell);
        }
        return true;
    }
    bool plan_loop(llvm::Loop& loop, const llvm::DominatorTree& dominators, const llvm::LoopInfo& loops, Plan& plan) const {
        Effects effects;
        std::map<Cell, std::size_t> seen;
        std::vector<std::pair<Cell, unsigned>> written; // in program order, so the output is the same each time
        for (const auto* block : loop.blocks())
            for (const auto& at : *block) {
                add_effects(at, effects);
                const auto* store = llvm::dyn_cast<llvm::StoreInst>(&at);
                const auto stored = store ? kind(store->getValueOperand()) & (Handle | Text) : 0u;
                if (!stored) continue;
                const auto cell = cell_of(store->getPointerOperand());
                if (!cell.slot) continue; // an escape, see add_effects
                const auto [place, fresh] = seen.emplace(cell, written.size());
                if (fresh) written.emplace_back(cell, stored);
                else written[place->second].second |= stored;
            }
        plan.before = loop.getLoopPredecessor();
        plan.header = loop.getHeader();
        if (!plan.before) return false;
        // Moving a record would leave the handle inside another one behind.
        const bool records_known = !effects.escapes &&
            keep(Handle, written, loop, dominators, loops, plan.kept_records) &&
            !(effects.nests && !plan.kept_records.empty());
        plan.records = effects.creates && records_known;
        plan.text = effects.makes_text && !effects.text_escapes &&
            !(effects.text_in_records && !(records_known && plan.kept_records.empty())) &&
            keep(Text, written, loop, dominators, loops, plan.kept_text);
        if (!plan.records && !plan.text) return false;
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
    // One kind of value: a mark before the loop, a release at the end of a round.
    struct Release {
        llvm::FunctionCallee end;
        llvm::Value *mark, *kept;
        const std::vector<Cell>* cells;
    };
    Release begin_release(llvm::Function& function, const Plan& plan, const std::vector<Cell>& cells,
                          const char* begin, const char* end, const llvm::Twine& name) {
        auto& context = module_.getContext();
        auto* pointer = native_pointer_type(context, i64_);
        auto mark = module_.getOrInsertFunction(begin, llvm::FunctionType::get(i64_, {}, false));
        auto release = module_.getOrInsertFunction(end,
            llvm::FunctionType::get(llvm::Type::getInt32Ty(context), {i64_, pointer, i64_}, false));
        for (const auto& cell : cells) clear_first(cell);
        auto* marked = llvm::IRBuilder<>(plan.before->getTerminator()).CreateCall(mark, {}, name);
        llvm::Value* kept = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(pointer));
        if (!cells.empty()) {
            auto& entry = function.getEntryBlock();
            kept = llvm::IRBuilder<>(&entry, entry.begin()).CreateAlloca(
                i64_, llvm::ConstantInt::get(i64_, cells.size()), name + ".kept");
        }
        return {release, marked, kept, &cells};
    }
    void apply(llvm::Function& function, const Plan& plan) {
        std::vector<Release> releases;
        if (plan.records) releases.push_back(begin_release(function, plan, plan.kept_records,
            "ores_record_round_begin", "ores_record_round_end", "record.round"));
        if (plan.text) releases.push_back(begin_release(function, plan, plan.kept_text,
            "ores_string_region_mark", "ores_string_region_release", "text.round"));
        for (auto* latch : plan.latches) {
            auto* jump = latch->getTerminator();
            if (jump->getNumSuccessors() != 1) {
                // Only the way back to the header ends a round.
                auto* again = llvm::BasicBlock::Create(module_.getContext(), "round.end", &function);
                jump->replaceSuccessorWith(plan.header, again);
                plan.header->replacePhiUsesWith(latch, again);
                jump = llvm::IRBuilder<>(again).CreateBr(plan.header);
            }
            llvm::IRBuilder<> builder(jump);
            for (const auto& release : releases) {
                const auto& cells = *release.cells;
                const auto place = [&](std::size_t i) {
                    return builder.CreateGEP(i64_, release.kept, llvm::ConstantInt::get(i64_, i));
                };
                for (std::size_t i = 0; i < cells.size(); ++i)
                    builder.CreateStore(builder.CreateLoad(i64_, address(builder, cells[i])), place(i));
                builder.CreateCall(release.end, {release.mark, release.kept, llvm::ConstantInt::get(i64_, cells.size())});
                for (std::size_t i = 0; i < cells.size(); ++i)
                    builder.CreateStore(builder.CreateLoad(i64_, place(i)), address(builder, cells[i]));
            }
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
    bool text_in_memory_ = false, text_in_arrays_ = false;
};

inline void release(llvm::Module& module, const Facts& facts) { Pass(module, facts).run(); }

} // namespace oreslang::native_record_rounds_v1
