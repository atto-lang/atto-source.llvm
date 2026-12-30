#pragma once
#include "oreslang/backend/LlvmCompat.hpp"
#include "oreslang/frontend/CallableSelector.hpp"
#include "oreslang/frontend/CounterPlan.hpp"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include <stdexcept>
#include <unordered_map>

namespace oreslang::counter {

// Lower the checked hosted subset into the same module as ordinary core
// functions. Only the opaque cell and task operations cross the C ABI.
class Emitter {
    using Declarations = std::unordered_map<std::string, llvm::Function*>;
    llvm::Module& module;
    const Plan& plan;
    const Declarations& core;
    llvm::IRBuilder<> b;
    llvm::Function* fn = nullptr;
    std::unordered_map<std::string, llvm::AllocaInst*> locals;
    std::unordered_map<std::string, llvm::Value*> tasks;
    std::vector<std::pair<Type, llvm::Value*>> owned;
    bool main = false;

    llvm::Type* type(Type t) {
        switch (t) {
        case Type::U64:
        case Type::Int:
            return b.getInt64Ty();
        case Type::Float:
            return b.getDoubleTy();
        case Type::Bool:
            return b.getInt1Ty();
        case Type::Void:
            return b.getVoidTy();
        default:
            return native_pointer_type(module.getContext(), b.getInt8Ty());
        }
    }
    llvm::BasicBlock* block(const char* name) {
        return llvm::BasicBlock::Create(module.getContext(), name, fn);
    }
    void bind(const std::string& id, llvm::Value* value) {
        // Loop-local declarations reuse one stack slot per syntactic binding.
        auto& entry = fn->getEntryBlock();
        llvm::IRBuilder<> start(&entry, entry.begin());
        auto* slot = start.CreateAlloca(value->getType(), nullptr, id);
        b.CreateStore(value, slot);
        locals[id] = slot;
    }
    llvm::Value* read(const std::string& id) {
        auto* slot = locals.at(id);
        return b.CreateLoad(slot->getAllocatedType(), slot);
    }
    llvm::Value* runtime(const std::string& operation, llvm::Type* result,
                         llvm::ArrayRef<llvm::Value*> args) {
        std::vector<llvm::Type*> params;
        for (auto* v : args)
            params.push_back(v->getType());
        auto* signature = llvm::FunctionType::get(result, params, false);
        auto callee = module.getOrInsertFunction("atto_counter_" + operation, signature);
        return b.CreateCall(callee, args);
    }
    llvm::Value* expression(const Expr& e) {
        switch (e.op) {
        case Expr::Empty:
            return nullptr;
        case Expr::Local:
            return read(e.name);
        case Expr::Int:
            return b.getInt64(e.integer);
        case Expr::Float:
            return llvm::ConstantFP::get(b.getDoubleTy(), e.real);
        case Expr::Bool:
            return b.getInt1(e.integer);
        case Expr::Text:
            return native_global_string_ptr(b, e.name, "counter.text");
        case Expr::Or: {
            auto* left = expression(e.args[0]);
            auto* origin = b.GetInsertBlock();
            auto* rhs = block("or.rhs");
            auto* done = block("or.done");
            b.CreateCondBr(left, done, rhs);
            b.SetInsertPoint(rhs);
            auto* right = expression(e.args[1]);
            auto* end = b.GetInsertBlock();
            b.CreateBr(done);
            b.SetInsertPoint(done);
            auto* value = b.CreatePHI(b.getInt1Ty(), 2);
            value->addIncoming(b.getTrue(), origin);
            value->addIncoming(right, end);
            return value;
        }
        default:
            break;
        }
        std::vector<llvm::Value*> args;
        for (const auto& arg : e.args)
            args.push_back(expression(arg));
        switch (e.op) {
        case Expr::Std:
            return b.CreateCall(module.getFunction("sharded_counter." + e.name), args);
        case Expr::Core: {
            auto* target = core.at(native_function_slot(plan.core_prefix + e.name, args.size()));
            auto* result = b.CreateCall(target, args);
            if (e.type == Type::Bool) return b.CreateICmpNE(result, b.getInt64(0));
            return result;
        }
        case Expr::Intrinsic:
            return runtime(e.name, type(e.type), args);
        case Expr::Not:
            return b.CreateNot(args[0]);
        case Expr::WrappingAdd:
            return b.CreateAdd(args[0], args[1]);
        case Expr::Add: {
            if (e.type == Type::Float) return b.CreateFAdd(args[0], args[1]);
            auto* pair = b.CreateCall(
                native_intrinsic(module, llvm::Intrinsic::sadd_with_overflow, {b.getInt64Ty()}), args);
            auto* fail = block("overflow");
            auto* next = block("checked");
            b.CreateCondBr(b.CreateExtractValue(pair, 1), fail, next);
            b.SetInsertPoint(fail);
            b.CreateCall(native_trap(module));
            b.CreateUnreachable();
            b.SetInsertPoint(next);
            return b.CreateExtractValue(pair, 0);
        }
        default:
            break;
        }
        const bool fp = e.args[0].type == Type::Float;
        switch (e.op) {
        case Expr::Less:
            if (e.args[0].type == Type::U64) return b.CreateICmpULT(args[0], args[1]);
            return fp ? b.CreateFCmpOLT(args[0], args[1]) : b.CreateICmpSLT(args[0], args[1]);
        case Expr::Greater:
            if (e.args[0].type == Type::U64) return b.CreateICmpUGT(args[0], args[1]);
            return fp ? b.CreateFCmpOGT(args[0], args[1]) : b.CreateICmpSGT(args[0], args[1]);
        case Expr::Equal:
            return fp ? b.CreateFCmpOEQ(args[0], args[1]) : b.CreateICmpEQ(args[0], args[1]);
        case Expr::NotEqual:
            return fp ? b.CreateFCmpUNE(args[0], args[1]) : b.CreateICmpNE(args[0], args[1]);
        default:
            throw std::runtime_error("unexpected counter expression");
        }
    }

    void statements(const std::vector<Statement>& body) {
        auto outer = locals;
        for (const auto& s : body) {
            switch (s.op) {
            case Statement::Bind: {
                auto* value = expression(s.expr);
                bind(s.name, value);
                if (handle(s.expr.type)) owned.emplace_back(s.expr.type, value);
                break;
            }
            case Statement::Assign:
                b.CreateStore(expression(s.expr), locals.at(s.name));
                break;
            case Statement::Call:
                expression(s.expr);
                break;
            case Statement::Return:
                if (main) {
                    for (const auto& item : owned)
                        runtime(item.first == Type::FloatHandle ? "drop_f64" : "drop_i64", b.getVoidTy(),
                                {item.second});
                    b.CreateRet(b.getInt32(0));
                } else if (s.expr.op == Expr::Empty)
                    b.CreateRetVoid();
                else
                    b.CreateRet(expression(s.expr));
                break;
            case Statement::Fail:
                runtime("invalid_width", b.getVoidTy(), {});
                b.CreateUnreachable();
                break;
            case Statement::If: {
                auto* yes = block("if.true");
                auto* next = block("if.done");
                auto* condition = expression(s.expr);
                b.CreateCondBr(condition, yes, next);
                b.SetInsertPoint(yes);
                statements(s.body);
                if (!native_block_has_terminator(b.GetInsertBlock())) b.CreateBr(next);
                b.SetInsertPoint(next);
                break;
            }
            case Statement::Loop: {
                auto* test = block("for.test");
                auto* run = block("for.body");
                auto* next = block("for.done");
                bind(s.name, b.getInt64(0));
                b.CreateBr(test);
                b.SetInsertPoint(test);
                auto* limit = expression(s.expr);
                b.CreateCondBr(b.CreateICmpSLT(read(s.name), limit), run, next);
                b.SetInsertPoint(run);
                statements(s.body);
                if (!native_block_has_terminator(b.GetInsertBlock())) {
                    // i < limit <= INT64_MAX and the induction variable is immutable.
                    b.CreateStore(b.CreateAdd(read(s.name), b.getInt64(1)), locals.at(s.name));
                    b.CreateBr(test);
                }
                b.SetInsertPoint(next);
                locals.erase(s.name);
                break;
            }
            case Statement::Spawn: {
                Emitter worker(module, plan, core);
                auto* entry = worker.begin("counter.task." + s.name, b.getVoidTy(),
                                           {native_pointer_type(module.getContext(), b.getInt8Ty())});
                worker.bind(s.capture, entry->getArg(0));
                worker.statements(s.body);
                auto* slot = b.getInt64(tasks.size() + 1);
                tasks[s.name] = runtime("spawn", native_pointer_type(module.getContext(), b.getInt8Ty()),
                                        {entry, read(s.capture), slot});
                break;
            }
            case Statement::Join:
                runtime("join", b.getVoidTy(), {tasks.at(s.name)});
                break;
            }
        }
        locals = std::move(outer);
    }

    llvm::Function* begin(const std::string& name, llvm::Type* result, llvm::ArrayRef<llvm::Type*> params) {
        if (module.getNamedValue(name)) throw std::runtime_error("counter symbol collision");
        fn = llvm::Function::Create(llvm::FunctionType::get(result, params, false),
                                    main ? llvm::Function::ExternalLinkage : llvm::Function::InternalLinkage,
                                    name, module);
        b.SetInsertPoint(block("entry"));
        return fn;
    }

  public:
    Emitter(llvm::Module& m, const Plan& p, const Declarations& declarations)
        : module(m), plan(p), core(declarations), b(m.getContext()) {}

    void emit() {
        for (const auto& function : plan.library) {
            std::vector<llvm::Type*> params;
            for (const auto& param : function.params)
                params.push_back(type(param.second));
            begin("sharded_counter." + function.name, type(function.result), params);
            locals.clear();
            for (std::size_t i = 0; i < params.size(); ++i)
                bind(function.params[i].first, fn->getArg(i));
            statements(function.body);
        }
        locals.clear();
        main = true;
        begin("main", b.getInt32Ty(), {});
        statements(plan.main.body);
    }
};
} // namespace oreslang::counter
