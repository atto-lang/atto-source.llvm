#include "oreslang/types/BorrowReportV1.hpp"

#include "oreslang/frontend/AstNames.hpp"
#include "oreslang/frontend/NativeOresiV1Admission.hpp"
#include "oreslang/frontend/Parser.hpp"
#include "oreslang/types/OwnershipChecker.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace oreslang::borrow_report {
namespace {

constexpr std::size_t kMaxInstructions = 4096;
constexpr std::size_t kMaxBlocks = 1024;
constexpr unsigned kMaxDepth = 128;

struct Unsupported : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string json(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out + "\"";
}

const char* statement_kind_name(Statement::Kind kind) {
    switch (kind) {
        case Statement::Kind::Call: return "call";
        case Statement::Kind::FieldWrite: return "field-write";
        case Statement::Kind::ScalarWrite: return "assignment";
        case Statement::Kind::Defer: return "defer";
        case Statement::Kind::Conditional: return "if";
        case Statement::Kind::ScopedLocal: return "scoped-local";
        case Statement::Kind::ArrayCommitFilled: return "array-commit";
        case Statement::Kind::ForEach: return "for-each";
        case Statement::Kind::ForIndex: return "for-index";
        case Statement::Kind::Loop: return "loop";
        case Statement::Kind::Break: return "break";
        case Statement::Kind::Continue: return "continue";
        case Statement::Kind::Return: return "return";
        case Statement::Kind::Throw: return "throw";
        case Statement::Kind::UsingTelemetrySpan: return "using-span";
        case Statement::Kind::TelemetryLogInfo: return "log-info";
    }
    return "unknown";
}

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

using K = Expression::Kind;

bool is_scalar_operator(K kind) {
    switch (kind) {
        case K::Negate: case K::Abs: case K::LogicalNot: case K::Cast:
        case K::Add: case K::Subtract: case K::Multiply: case K::Remainder: case K::Modulo:
        case K::Divide: case K::BitAnd: case K::BitXor: case K::BitOr:
        case K::ShiftLeft: case K::ShiftRight: case K::ShiftUnsignedRight:
        case K::Equal: case K::NotEqual: case K::Less: case K::LessEqual:
        case K::Greater: case K::GreaterEqual:
        case K::LogicalAnd: case K::LogicalOr: case K::LogicalXor:
            return true;
        default:
            return false;
    }
}

/** Why a callable is outside the profile, or null when it may be lowered. */
const char* outside_profile(const Function& fn) {
    if (!fn.generic_parameters.empty()) return "generic callable";
    if (fn.scalar_while || fn.bounded_actor_churn) return "compiler-staged loop frame";
    if (!fn.actor_spawns.empty() || !fn.actor_sends.empty() || !fn.actor_stops.empty() ||
            !fn.actor_actions.empty() || !fn.actor_field_writes.empty() ||
            !fn.ready_await_actor.empty() || !fn.done_await_actor.empty() ||
            !fn.ready_future_name.empty() || !fn.ready_future_actor.empty())
        return "actor lifecycle or send";
    if (fn.async_source_i64 || !fn.source_tasks.empty() || !fn.actor_task_await_name.empty() ||
            !fn.future_pipelines.empty())
        return "async, task or future callable";
    if (fn.caught_throw_value || !fn.caught_throw_defers.empty() || !fn.catch_binding.empty())
        return "caught throw";
    // native_internal only hides a symbol from the object's exports (every
    // method carries it); the body is ordinary checked source.
    if (fn.foreign_import || !fn.c_export_u32_symbol.empty()) return "foreign or C-export callable";
    if (fn.has_declared_effects) return "callable with declared effects";
    return nullptr;
}

/** Structured lowering of one admitted function to canonical MIR. */
class Lowering {
public:
    Lowering(const Program& program) : program_(program) {}

    std::string lower(const Function& fn, std::string_view git_sha,
                      std::string_view source_sha, std::uint64_t function_id) {
        if (const char* reason = outside_profile(fn))
            throw Unsupported(std::string(reason) + " outside " + std::string(kProfile));
        result_class_ = fn.return_class;
        new_block();
        for (const auto& p : fn.parameters) {
            if (!p.generic_type.empty() || !p.structural_contract.empty() ||
                    !p.structural_fields.empty() || !p.pending_type_alias.empty())
                throw Unsupported("generic, alias or structural parameter");
            if (p.mode != Parameter::Mode::Value) {
                borrowed_parameter(p.name, p.mode == Parameter::Mode::BorrowMut, p.class_name.empty());
                continue;
            }
            define(p.name, p.class_name.empty());
            if (!p.class_name.empty()) class_of_[p.name] = p.class_name;
        }
        // Locals and statements are kept in separate lists; restore source order.
        struct Item { std::size_t offset; const LocalBinding* local; const Statement* stmt; };
        std::vector<Item> items;
        for (const auto& l : fn.locals) items.push_back({l.offset, &l, nullptr});
        for (const auto& s : fn.statements) items.push_back({s.offset, nullptr, &s});
        std::stable_sort(items.begin(), items.end(),
                         [](const Item& a, const Item& b) { return a.offset < b.offset; });
        for (std::size_t i = 1; i < items.size(); ++i)
            if (items[i].offset == items[i - 1].offset)
                throw Unsupported("locals and statements without a source order");
        ast_names::Names live;
        ast_names::add_tail_names(fn, live);
        std::vector<ast_names::Names> live_items(items.size() + 1);
        live_items[items.size()] = live;
        for (std::size_t i = items.size(); i-- > 0;) {
            const LocalBinding* made = items[i].local ? items[i].local : ast_names::declared(*items[i].stmt);
            if (items[i].local || items[i].stmt->kind != Statement::Kind::Return) live_items[i] = live_items[i + 1];
            if (made) live_items[i].erase(made->name);
            if (items[i].local) ast_names::add_names(*items[i].local, live_items[i]);
            else ast_names::add_names(*items[i].stmt, live_items[i]);
        }
        for (std::size_t i = 0; i < items.size(); ++i) {
            end_dead_loans(live_items[i]);
            live_after_ = live_items[i + 1];
            if (items[i].local) {
                binding(*items[i].local);
                continue;
            }
            if (statement(*items[i].stmt)) {
                // Every path returned inside the statement list itself.
                if (i + 1 != items.size() || !fn.early_returns.empty() || fn.result)
                    throw Unsupported("statements after a returning statement");
                return mir(git_sha, source_sha, function_id);
            }
        }
        end_dead_loans(live);
        for (const auto& guard : fn.early_returns) {
            if (guard.condition) effects(*guard.condition, 0);
            else {
                if (!guard.lhs || !guard.rhs) throw Unsupported("incomplete guard");
                effects(*guard.lhs, 0);
                effects(*guard.rhs, 0);
            }
            const std::size_t test = current_;
            const std::size_t taken = new_block();
            const std::size_t rest = new_block();
            successors_[test] = {taken, rest};
            current_ = taken;
            if (!guard.result) throw Unsupported("guard without a returned value");
            returned(guard.result.get());
            current_ = rest;
        }
        if (fn.returns_void && fn.result) throw Unsupported("void function with a result");
        if (!fn.returns_void && !fn.result) throw Unsupported("function without a result");
        returned(fn.result.get());
        return mir(git_sha, source_sha, function_id);
    }

private:
    struct LoanLocal {
        std::uint64_t loan;
        std::uint64_t owner;
        bool mutable_loan;
        bool scalar;
        bool named = false; // `val v = borrow! c`: ends after its last use
    };

    const Program& program_;
    std::map<std::string, std::uint64_t> owners_;
    std::map<std::uint64_t, bool> copy_;
    std::map<std::string, std::string> class_of_;
    std::map<std::string, LoanLocal> loans_; // borrow parameters and live named loans
    ast_names::Names live_after_; // names that can be used after the current statement
    // Names bound by each open nested statement list, innermost last. The
    // function body itself is not a scope here: the canonical exit drops
    // release its owners.
    std::vector<std::vector<std::string>> scopes_;
    /** An enclosing loop: the scopes a jump leaves and the edges it adds. */
    struct LoopFrame {
        std::size_t scope_depth;
        std::map<std::string, LoanLocal> loans; // live at the head of the loop
        ast_names::JumpNames jumps;
        std::vector<std::size_t> breaks;
        std::vector<std::size_t> continues;
    };
    std::vector<LoopFrame> loops_;
    std::string result_class_;
    std::size_t returns_ = 0;
    std::vector<std::vector<std::string>> blocks_;
    std::vector<std::vector<std::size_t>> successors_;
    std::size_t current_ = 0;
    std::size_t instructions_ = 0;
    std::uint64_t next_owner_ = 1;
    std::uint64_t next_loan_ = 1;

    void binding(const LocalBinding& b) {
        // `C d = new C()` in a block keeps its constructor as an expression,
        // or calls the function generated for it. Any other call that returns
        // the class makes a new owner in the same way.
        const bool constructed = b.record_view && b.initializer &&
            b.initializer->kind == K::RecordConstruct && b.initializer->name == b.class_name;
        const bool called = b.record_view && b.initializer && !b.class_name.empty() &&
            b.initializer->kind == K::Call;
        if (b.heap_owned || b.native_box_i64 || b.int_array || (b.record_view && !constructed && !called) ||
                !b.task_await_name.empty() || !b.future_await_name.empty() ||
                (b.explicit_factory_take && !called) || !b.array_record_class.empty() ||
                !b.pending_type_alias.empty())
            throw Unsupported("heap, array, record-view or awaited binding");
        if (owners_.count(b.name) || loans_.count(b.name))
            throw Unsupported("shadowing binding '" + b.name + "'");
        if (b.move_class) {
            if (b.move_source.empty() || !class_of_.count(b.move_source))
                throw Unsupported("move of a non-local class");
            const std::uint64_t from = owner(b.move_source);
            const std::uint64_t into = fresh(b.name, false);
            emit("{\"op\":\"Move\",\"from\":" + std::to_string(from) + ",\"into\":" +
                 std::to_string(into) + "}");
            class_of_[b.name] = b.class_name.empty() ? class_of_.at(b.move_source) : b.class_name;
            if (!scopes_.empty()) scopes_.back().push_back(b.name);
            return;
        }
        if (b.named_class_loan) {
            const std::string from = b.initializer->left->name;
            const bool writes = b.initializer->kind == K::BorrowMut;
            const auto outer = loans_.find(from);
            if (outer != loans_.end() && (writes || outer->second.mutable_loan))
                throw Unsupported("loan of a write loan");
            if (outer != loans_.end()) read_name(from);
            else if (!class_of_.count(from)) throw Unsupported("loan of a name that is not a class");
            const std::uint64_t lent = outer != loans_.end() ? outer->second.owner : owner(from);
            const std::uint64_t loan = next_loan_++;
            borrow(lent, loan, writes);
            loans_[b.name] = {loan, lent, writes, false, true};
            return;
        }
        if (b.new_class || constructed || called) {
            if (b.class_name.empty()) throw Unsupported("constructor without a class");
            if (called) call(*b.initializer, 0, b.class_name);
            else for (const auto& arg : constructed ? b.initializer->arguments : b.constructor_arguments) {
                if (!arg) throw Unsupported("missing constructor argument");
                effects(*arg, 0);
            }
            define(b.name, false);
            class_of_[b.name] = b.class_name;
            if (!scopes_.empty()) scopes_.back().push_back(b.name);
            return;
        }
        if (!b.class_name.empty()) throw Unsupported("class binding other than new or move");
        if (!b.initializer) throw Unsupported("binding without initializer");
        effects(*b.initializer, 0);
        define(b.name, true);
        if (!scopes_.empty()) scopes_.back().push_back(b.name);
    }

    /**
     * Lower a nested statement list as a lexical scope. True when no path
     * falls out of its end (each one returned or jumped).
     */
    bool statements(const std::vector<Statement>& list) {
        scopes_.emplace_back();
        bool ended = false;
        const ast_names::Names after = live_after_;
        const auto live = ast_names::live_before(list, after,
            loops_.empty() ? nullptr : &loops_.back().jumps);
        for (std::size_t i = 0; i < list.size() && !ended; ++i) {
            end_dead_loans(live[i]);
            live_after_ = live[i + 1];
            ended = statement(list[i]);
            if (ended && i + 1 != list.size())
                throw Unsupported("unreachable statements after a return or jump");
        }
        live_after_ = after;
        if (!ended) {
            end_dead_loans(after);
            drop_scope(scopes_.back());
        }
        close_scope();
        return ended;
    }

    /**
     * A scope's locals end here: a loop body introduces them again on the next
     * iteration. A class owner may have been moved on some path before this
     * edge, so it is released only if this scope still owns it.
     */
    void drop_scope(const std::vector<std::string>& names) {
        for (auto it = names.rbegin(); it != names.rend(); ++it) {
            const std::uint64_t id = owner(*it);
            emit(std::string("{\"op\":\"") + (copy_.at(id) ? "Drop" : "DropIfOwned") +
                 "\",\"owner\":" + std::to_string(id) + "}");
        }
    }

    void close_scope() {
        for (const auto& name : scopes_.back()) {
            owners_.erase(name);
            class_of_.erase(name);
        }
        scopes_.pop_back();
    }

    /** `break` / `continue`: end the scopes left, then record the edge. */
    void jump(bool is_break) {
        if (loops_.empty()) throw Unsupported("jump outside a loop");
        for (const auto& entry : loans_)
            if (!loops_.back().loans.count(entry.first)) end_borrow(entry.second.loan);
        for (std::size_t i = scopes_.size(); i > loops_.back().scope_depth; --i)
            drop_scope(scopes_[i - 1]);
        (is_break ? loops_.back().breaks : loops_.back().continues).push_back(current_);
    }

    /**
     * entry -> head -> body -> [step ->] head. With a condition the head tests
     * it and has an exit edge; `break` adds more. `continue` goes to the step
     * (or the head). The parser spells `while c { b }` as
     * `loop { if c { b } else { break; } }`. True when nothing leaves the loop
     * except returns.
     */
    bool loop(const std::vector<Statement>& body, const Expression* condition,
              const Expression* step, const std::string& counter, const ast_names::Names& after_loop) {
        const std::size_t returns_before = returns_;
        const std::size_t entry = current_;
        const std::size_t head = new_block();
        successors_[entry].push_back(head);
        if (condition) {
            effects(*condition, 0);
            const std::size_t first = new_block(); // grows successors_
            successors_[head].push_back(first);
        }
        loops_.push_back({scopes_.size(), loans_, {after_loop, live_after_}, {}, {}});
        const bool ended = statements(body);
        const LoopFrame frame = std::move(loops_.back());
        loops_.pop_back();
        loans_ = frame.loans;
        std::vector<std::size_t> backs = frame.continues;
        if (!ended) backs.push_back(current_);
        if (step && !backs.empty()) {
            const std::size_t update = new_block();
            for (const std::size_t block : backs) successors_[block].push_back(update);
            effects(*step, 0);
            emit("{\"op\":\"Write\",\"owner\":" + std::to_string(owner(counter)) + "}");
            backs.assign(1, current_);
        }
        for (const std::size_t block : backs) successors_[block].push_back(head);
        std::vector<std::size_t> exits = frame.breaks;
        const bool breaks = !exits.empty();
        if (condition && !breaks) exits.push_back(head);
        if (condition && breaks) {
            // Each break has ended the loans that are not used after the loop,
            // so the other exit does the same on an edge of its own.
            const std::size_t leave = new_block();
            successors_[head].push_back(leave);
            end_dead_loans(after_loop);
            exits.push_back(leave);
        } else if (breaks) {
            for (auto it = loans_.begin(); it != loans_.end();)
                it = it->second.named && !after_loop.count(it->first) ? loans_.erase(it) : std::next(it);
        }
        if (exits.empty()) {
            if (returns_ == returns_before) throw Unsupported("loop without an exit");
            return true;
        }
        const std::size_t after = new_block();
        for (const std::size_t block : exits) successors_[block].push_back(after);
        return false;
    }

    /** `for (let i = a; c; i = s) { b }`: the counter's scope is the loop. */
    bool for_index(const Statement& s, const ast_names::Names& after_loop) {
        if (!s.branch_local || !s.condition || !s.loop_step) throw Unsupported("incomplete index loop");
        scopes_.emplace_back();
        binding(*s.branch_local);
        const bool ended = loop(s.then_statements, s.condition.get(), s.loop_step.get(),
                                s.branch_local->name, after_loop);
        if (!ended) drop_scope(scopes_.back());
        close_scope();
        return ended;
    }

    /** if / else as a structured CFG: test -> then, else -> join. True when neither arm falls through. */
    bool conditional(const Statement& s) {
        if (s.branch_local) throw Unsupported("branch-local binding");
        if (s.condition) effects(*s.condition, 0);
        else if (s.condition_lhs && s.condition_rhs) {
            effects(*s.condition_lhs, 0);
            effects(*s.condition_rhs, 0);
        } else throw Unsupported("if without a condition");
        const std::size_t test = current_;
        const std::size_t then_block = new_block();
        const std::size_t else_block = new_block();
        successors_[test] = {then_block, else_block};
        current_ = then_block;
        const auto entry_loans = loans_;
        const bool then_returns = statements(s.then_statements);
        const std::size_t then_end = current_;
        const auto then_loans = std::move(loans_);
        loans_ = entry_loans;
        current_ = else_block;
        const bool else_returns = statements(s.else_statements);
        if (else_returns) loans_ = then_loans; // an arm that goes on ends the same loans
        const std::size_t else_end = current_;
        if (then_returns && else_returns) return true;
        const std::size_t join = new_block();
        if (!then_returns) successors_[then_end].push_back(join);
        if (!else_returns) successors_[else_end].push_back(join);
        current_ = join;
        return false;
    }

    /** One statement. True when every path through it returned or jumped. */
    bool statement(const Statement& s) {
        ast_names::Names after_loop;
        if (ast_names::repeats(s)) {
            after_loop = live_after_;
            ast_names::add_names(s, live_after_);
        }
        switch (s.kind) {
            case Statement::Kind::Return:
                returned(s.expression.get());
                return true;
            case Statement::Kind::Conditional:
                return conditional(s);
            case Statement::Kind::Loop:
                return loop(s.then_statements, nullptr, nullptr, {}, after_loop);
            case Statement::Kind::ForIndex:
                return for_index(s, after_loop);
            case Statement::Kind::Break:
            case Statement::Kind::Continue:
                jump(s.kind == Statement::Kind::Break);
                return true;
            case Statement::Kind::UsingTelemetrySpan:
                // The span token is compiler-owned; the body is an ordinary scope.
                return statements(s.then_statements);
            case Statement::Kind::TelemetryLogInfo:
                if (s.expression) throw Unsupported("log-info with an operand");
                return false;
            case Statement::Kind::ScopedLocal:
                if (!s.branch_local) throw Unsupported("scoped local without a binding");
                binding(*s.branch_local);
                return false;
            case Statement::Kind::Call:
                if (!s.expression) throw Unsupported("call statement without a call");
                effects(*s.expression, 0);
                return false;
            case Statement::Kind::ScalarWrite: {
                if (!s.expression || s.receiver.empty()) throw Unsupported("incomplete assignment");
                if (loans_.count(s.receiver) || class_of_.count(s.receiver))
                    throw Unsupported("assignment to a borrow or class local");
                const std::uint64_t target = owner(s.receiver);
                effects(*s.expression, 0);
                emit("{\"op\":\"Write\",\"owner\":" + std::to_string(target) + "}");
                return false;
            }
            case Statement::Kind::FieldWrite: {
                if (!s.expression || s.receiver.empty()) throw Unsupported("incomplete field write");
                effects(*s.expression, 0);
                const auto loan = loans_.find(s.receiver);
                if (loan != loans_.end()) {
                    write_through(loan->second);
                    return false;
                }
                if (!class_of_.count(s.receiver)) throw Unsupported("field write to a non-class local");
                emit("{\"op\":\"Write\",\"owner\":" + std::to_string(owner(s.receiver)) + "}");
                return false;
            }
            default:
                throw Unsupported(std::string(statement_kind_name(s.kind)) + " statement outside " +
                                  std::string(kProfile));
        }
    }

    /** The value read by a return, then the body's loans end and the path exits. */
    void returned(const Expression* value) {
        if (!result_class_.empty()) class_result(value);
        else if (value) effects(*value, 0);
        ++returns_;
        for (const auto& entry : loans_) end_borrow(entry.second.loan);
        emit("{\"op\":\"Return\"}");
    }

    /** A returned class leaves the function: an owner moves out, or is made here. */
    void class_result(const Expression* value) {
        if (value && value->kind == K::Variable && class_of_.count(value->name)) {
            const std::uint64_t from = owner(value->name);
            const std::uint64_t into = next_owner_++;
            emit("{\"op\":\"Move\",\"from\":" + std::to_string(from) + ",\"into\":" + std::to_string(into) + "}");
            return;
        }
        const bool constructed = value && value->kind == K::RecordConstruct && value->name == result_class_;
        if (!constructed && !(value && value->kind == K::Call))
            throw Unsupported("class result that is not an owner, a constructor or a call");
        if (!constructed) call(*value, 0, result_class_);
        else for (const auto& arg : value->arguments) {
            if (!arg) throw Unsupported("missing constructor argument");
            effects(*arg, 0);
        }
        const std::uint64_t made = next_owner_++;
        emit("{\"op\":\"Init\",\"owner\":" + std::to_string(made) + ",\"copy\":false,\"send\":false}");
    }

    /** The root local of a field path `x.a.b`, or empty. */
    static std::string field_root(const Expression& e) {
        const Expression* at = &e;
        while (at->kind == K::Field && at->left) at = at->left.get();
        return at->kind == K::Variable ? at->name : std::string();
    }

    void write_through(const LoanLocal& loan) {
        if (!loan.mutable_loan) throw Unsupported("write through a shared borrow");
        emit("{\"op\":\"WriteThrough\",\"owner\":" + std::to_string(loan.owner) +
             ",\"loan\":" + std::to_string(loan.loan) + "}");
    }

    void read_name(const std::string& name) {
        const auto loan = loans_.find(name);
        if (loan != loans_.end()) {
            emit("{\"op\":\"ReadThrough\",\"owner\":" + std::to_string(loan->second.owner) +
                 ",\"loan\":" + std::to_string(loan->second.loan) + "}");
            return;
        }
        emit("{\"op\":\"Read\",\"owner\":" + std::to_string(owner(name)) + "}");
    }

    /** Ownership effects of evaluating a scalar-valued expression, left to right. */
    void effects(const Expression& e, unsigned depth) {
        if (depth > kMaxDepth) throw Unsupported("expression depth budget exceeded");
        // A pipeline stage is an ordinary call whose first argument is the
        // piped value, so it needs no case of its own.
        if (e.native_box_read || e.trap_origin || !e.recur_names.empty())
            throw Unsupported("box, trap or recur expression");
        switch (e.kind) {
            case K::Integer: case K::Boolean: case K::String:
                return;
            case K::Variable:
                if (class_of_.count(e.name) ||
                        (loans_.count(e.name) && !loans_.at(e.name).scalar))
                    throw Unsupported("class value used outside a call argument or field read");
                read_name(e.name);
                return;
            case K::Field: {
                const std::string root = field_root(e);
                if (root.empty()) throw Unsupported("field of a non-local value");
                if (!class_of_.count(root) && !(loans_.count(root) && !loans_.at(root).scalar))
                    throw Unsupported("field of a non-class local");
                read_name(root);
                return;
            }
            // The first operand of a write is `left`; the rest are arguments.
            // Option and Result hold scalars here, so building one or reading
            // its payload only reads the operands.
            case K::Console: case K::SumConstruct: case K::SumAccess:
                if (e.left) effects(*e.left, depth + 1);
                for (const auto& arg : e.arguments) if (arg) effects(*arg, depth + 1);
                return;
            case K::Conditional:
                if (contains_take(e)) throw Unsupported("ownership transfer inside a conditional");
                if (e.condition) effects(*e.condition, depth + 1);
                if (e.condition_lhs) effects(*e.condition_lhs, depth + 1);
                if (e.condition_rhs) effects(*e.condition_rhs, depth + 1);
                if (!e.when_true || !e.when_false) throw Unsupported("incomplete conditional");
                effects(*e.when_true, depth + 1);
                effects(*e.when_false, depth + 1);
                return;
            case K::Call:
                call(e, depth);
                return;
            default:
                break;
        }
        if (is_scalar_operator(e.kind)) {
            if (e.left) effects(*e.left, depth + 1);
            if (e.right) effects(*e.right, depth + 1);
            if (!e.arguments.empty()) throw Unsupported("operator with call arguments");
            return;
        }
        throw Unsupported("expression kind outside " + std::string(kProfile));
    }

    static bool contains_take(const Expression& e) {
        if (e.kind == K::Take) return true;
        for (const Expression* child : {e.left.get(), e.right.get(), e.condition.get(),
                                        e.condition_lhs.get(), e.condition_rhs.get(),
                                        e.when_true.get(), e.when_false.get()})
            if (child && contains_take(*child)) return true;
        for (const auto& arg : e.arguments) if (arg && contains_take(*arg)) return true;
        return false;
    }

    const Function* callee(const Expression& call) const {
        const Function* found = nullptr;
        for (const auto& fn : program_.functions) {
            if (fn.name != call.name || fn.parameters.size() != call.arguments.size()) continue;
            if (found) throw Unsupported("overloaded callee");
            found = &fn;
        }
        return found;
    }

    /**
     * A direct call: arguments left to right. A class argument to a borrow
     * formal is a call-scoped loan (Borrow before, EndBorrow after); a borrow
     * local passed on is a read or a write through its loan. Scalars are reads. Only a
     * binding may take a class result, and it names the class it expects.
     */
    void call(const Expression& e, unsigned depth, const std::string& result_class = {}) {
        if (e.type_arguments_present || !e.type_arguments.empty() || e.named_pun)
            throw Unsupported("generic or named-argument call");
        const Function* fn = callee(e);
        if (!fn) throw Unsupported("call of an unknown function or arity mismatch");
        if (fn->return_class != result_class) throw Unsupported("call with a class result");
        std::vector<std::uint64_t> call_loans, received;
        for (std::size_t i = 0; i < e.arguments.size(); ++i) {
            const Expression& arg = *e.arguments[i];
            const Parameter& formal = fn->parameters[i];
            if (!formal.class_name.empty() && (arg.kind == K::Take || arg.moved_class_argument)) {
                // The callee receives the value and releases it before it returns.
                if (!arg.left || arg.left->kind != K::Variable) throw Unsupported("transfer of an unnamed value");
                const std::uint64_t from = owner(arg.left->name);
                received.push_back(next_owner_++);
                emit("{\"op\":\"Move\",\"from\":" + std::to_string(from) + ",\"into\":" +
                     std::to_string(received.back()) + "}");
                continue;
            }
            if (formal.mode == Parameter::Mode::Value) {
                if (!formal.class_name.empty()) throw Unsupported("by-value class argument");
                effects(arg, depth + 1);
                continue;
            }
            const Expression* target = &arg;
            if ((arg.kind == K::Borrow || arg.kind == K::BorrowMut) && arg.left) target = arg.left.get();
            if (target->kind != K::Variable) throw Unsupported("borrowed argument is not a name");
            const bool mutable_formal = formal.mode == Parameter::Mode::BorrowMut;
            const auto through = loans_.find(target->name);
            if (through != loans_.end()) {
                if (!mutable_formal) {
                    read_name(target->name);
                    continue;
                }
                // The callee writes through this loan. Nothing else can use the
                // loan during the call, so a write here says the same.
                for (std::size_t j = 0; j < e.arguments.size(); ++j) {
                    ast_names::Names names;
                    if (j != i) ast_names::add_names(*e.arguments[j], names);
                    if (names.count(target->name))
                        throw Unsupported("loan passed on for writing and used in the same call");
                }
                write_through(through->second);
                continue;
            }
            const std::uint64_t source = owner(target->name);
            const std::uint64_t loan = next_loan_++;
            borrow(source, loan, mutable_formal);
            call_loans.push_back(loan);
        }
        for (auto it = call_loans.rbegin(); it != call_loans.rend(); ++it) end_borrow(*it);
        for (auto it = received.rbegin(); it != received.rend(); ++it)
            emit("{\"op\":\"Drop\",\"owner\":" + std::to_string(*it) + "}");
    }

    void borrow(std::uint64_t lent, std::uint64_t loan, bool writes) {
        emit("{\"op\":\"Borrow\",\"owner\":" + std::to_string(lent) + ",\"loan\":" +
             std::to_string(loan) + ",\"kind\":\"" + (writes ? "Mutable" : "Shared") + "\"}");
    }

    void end_borrow(std::uint64_t loan) {
        emit("{\"op\":\"EndBorrow\",\"loan\":" + std::to_string(loan) + "}");
    }

    /** Ends each named loan that no later statement can use. */
    void end_dead_loans(const ast_names::Names& live) {
        for (auto it = loans_.begin(); it != loans_.end();) {
            if (!it->second.named || live.count(it->first)) { ++it; continue; }
            end_borrow(it->second.loan);
            it = loans_.erase(it);
        }
    }

    /** A formal received by borrow: a loan on caller-owned storage. */
    void borrowed_parameter(const std::string& name, bool mutable_loan, bool scalar) {
        if (owners_.count(name) || loans_.count(name)) throw Unsupported("duplicate parameter");
        // The synthetic owner stands for the caller's storage. It is Copy so
        // the drop plan never frees it in this function.
        const std::uint64_t storage = define("$caller:" + name, true);
        const std::uint64_t loan = next_loan_++;
        borrow(storage, loan, mutable_loan);
        loans_[name] = {loan, storage, mutable_loan, scalar};
    }

    std::uint64_t fresh(const std::string& name, bool is_copy) {
        const std::uint64_t id = next_owner_++;
        owners_[name] = id;
        copy_[id] = is_copy;
        return id;
    }

    std::uint64_t define(const std::string& name, bool is_copy) {
        const std::uint64_t id = fresh(name, is_copy);
        emit("{\"op\":\"Init\",\"owner\":" + std::to_string(id) + ",\"copy\":" +
             (is_copy ? "true" : "false") + ",\"send\":false}");
        return id;
    }

    std::uint64_t owner(const std::string& name) const {
        const auto found = owners_.find(name);
        if (found == owners_.end()) throw Unsupported("name '" + name + "' is not a local owner");
        return found->second;
    }

    std::size_t new_block() {
        if (blocks_.size() >= kMaxBlocks) throw Unsupported("block budget exceeded");
        blocks_.emplace_back();
        successors_.emplace_back();
        current_ = blocks_.size() - 1;
        return current_;
    }

    void emit(std::string op) {
        if (++instructions_ > kMaxInstructions) throw Unsupported("instruction budget exceeded");
        blocks_[current_].push_back(std::move(op));
    }

    std::string mir(std::string_view git_sha, std::string_view source_sha, std::uint64_t function_id) const {
        std::string out, ids;
        std::uint64_t id = 0;
        for (std::size_t b = 0; b < blocks_.size(); ++b) {
            if (b) out += ',';
            out += "{\"id\":" + std::to_string(b) + ",\"instructions\":[";
            for (std::size_t i = 0; i < blocks_[b].size(); ++i) {
                ++id;
                const std::string& op = blocks_[b][i];
                const char* effect = op == "{\"op\":\"Return\"}" ? "Control" : "Ownership";
                if (i) out += ',';
                if (id > 1) ids += ',';
                // The source node id is the instruction ordinal, not an
                // authenticated AST node identity.
                out += "{\"instructionId\":" + std::to_string(id) + ",\"sourceNodeId\":" +
                       std::to_string(id) + ",\"effect\":\"" + effect + "\",\"op\":" + op + "}";
                ids += std::to_string(id);
            }
            out += "],\"successors\":[";
            for (std::size_t k = 0; k < successors_[b].size(); ++k) {
                if (k) out += ',';
                out += std::to_string(successors_[b][k]);
            }
            out += "]}";
        }
        return "{\"version\":\"atto-borrow-mir-v1\",\"producer\":{\"compilerGitSha\":" + json(git_sha) +
               ",\"sourceSha256\":" + json(source_sha) + ",\"sourceUnitId\":1,\"functionId\":" +
               std::to_string(function_id) + "},\"entry\":0,\"expectedInstructionIds\":[" + ids +
               "],\"blocks\":[" + out + "]}";
    }
};

std::string line(std::string_view function, const std::string& local, const std::string& mir,
                 std::string_view path, std::string_view sha) {
    return "{\"schema\":" + json(kSchema) + ",\"backend\":\"llvm\",\"compilerGitSha\":" + json(sha) +
           ",\"sourcePath\":" + json(path) + ",\"case\":null,\"function\":" + json(function) +
           ",\"local\":" + local + "," + mir + ",\"note\":" +
           json("atto-source.llvm BorrowReportV1 " + std::string(kProfile) +
                "; AST lowering beside OwnershipChecker (not an independent census)") +
           "}\n";
}

std::string local_reject(const std::string& message) {
    return "{\"verdict\":\"reject\",\"code\":" + json(code_of(message)) + ",\"message\":" +
           json(message) + "}";
}

std::string module_reject(const std::string& code, const std::string& message, const char* why,
                          std::string_view path, std::string_view sha) {
    return line("<module>", "{\"verdict\":\"reject\",\"code\":" + json(code) + ",\"message\":" +
                json(message) + "}",
                std::string("\"mirUnavailable\":") + json(why), path, sha);
}

} // namespace

std::string code_of(std::string_view message) {
    // An explicit diagnostic prefix: E_NAME: ...
    if (message.size() > 2 && message.substr(0, 2) == "E_") {
        std::size_t end = 2;
        while (end < message.size() &&
               ((message[end] >= 'A' && message[end] <= 'Z') || message[end] == '_' ||
                (message[end] >= '0' && message[end] <= '9')))
            ++end;
        if (end < message.size() && message[end] == ':') return std::string(message.substr(0, end));
    }
    // A backend profile limit ("requires ... lowering", "unsupported") is not
    // an ownership verdict: it must never count as agreement or as stricter.
    if (contains(message, "lowering") || contains(message, "unsupported") ||
            contains(message, "not admitted") || contains(message, "UNSUPPORTED"))
        return "E_LLVM_PROFILE_LIMIT";
    // Ownership family codes (atto-borrow-checker.rs conformance registry).
    if (contains(message, "moved") || contains(message, "move ") || contains(message, "take"))
        return "E_MOVED";
    if (contains(message, "conflict") || contains(message, "record return requires")) return "E_BORROW";
    if (contains(message, "mutable") || contains(message, "exclusive") || contains(message, "let mut"))
        return "E_MUTABILITY";
    if (contains(message, "loan") || contains(message, "borrow")) return "E_BORROW";
    if (contains(message, "drop")) return "E_DROPPED";
    return "E_LLVM_OWNERSHIP_UNCLASSIFIED";
}

std::string report(std::string_view source, std::string_view source_path,
                   std::string_view compiler_git_sha) {
    const std::string sha = package_interface::sha256(
        std::vector<std::uint8_t>(source.begin(), source.end()));
    Program program;
    try {
        program = parse_unresolved_program(source);
    } catch (const std::exception& e) {
        return module_reject("E_PARSE", e.what(), "rejected before ownership analysis",
                             source_path, compiler_git_sha);
    }
    OwnershipCheckOrder order;
    std::string failure;
    set_ownership_check_order_observer(&order);
    try {
        resolve_and_validate_program(program);
    } catch (const std::exception& e) {
        failure = e.what();
        if (failure.empty()) failure = "rejected";
    }
    set_ownership_check_order_observer(nullptr);

    std::string out;
    if (!failure.empty() && !order.entered)
        return module_reject("E_TYPE", failure, "rejected before ownership analysis",
                             source_path, compiler_git_sha);
    // The checker stops at its first error. Functions it finished were
    // accepted; the one it was checking owns the error; later ones were never
    // checked and get no record. A failure outside the function loop is a
    // <module> record.
    const bool in_function = !failure.empty() && !order.functions_done && !order.functions.empty();
    std::map<std::string, int> names;
    for (const auto& fn : program.functions) ++names[fn.name];
    std::set<std::string> emitted;
    std::uint64_t function_id = 0;
    for (std::size_t i = 0; i < order.functions.size(); ++i) {
        const std::string& name = order.functions[i];
        const bool failing = in_function && i + 1 == order.functions.size();
        if (names[name] != 1 || emitted.count(name)) {
            if (failing)
                out += module_reject(code_of(failure), failure, "error in an overloaded or repeated function",
                                     source_path, compiler_git_sha);
            continue;
        }
        emitted.insert(name);
        ++function_id;
        const Function* fn = nullptr;
        for (const auto& candidate : program.functions) if (candidate.name == name) fn = &candidate;
        const std::string local = failing ? local_reject(failure)
                                          : std::string("{\"verdict\":\"accept\",\"code\":null}");
        std::string mir;
        try {
            mir = "\"mir\":" + Lowering(program).lower(*fn, compiler_git_sha, sha, function_id);
        } catch (const Unsupported& u) {
            mir = std::string("\"mirUnavailable\":") + json(u.what());
        }
        out += line(name, local, mir, source_path, compiler_git_sha);
    }
    if (!failure.empty() && !in_function) {
        // Ownership finished (or failed outside the function loop): a later
        // pass rejected, or a whole-module ownership rule did.
        const bool after = order.functions_done;
        out += module_reject(after ? "E_TYPE" : code_of(failure), failure,
                             after ? "rejected after ownership analysis"
                                   : "error outside a top-level function",
                             source_path, compiler_git_sha);
    }
    return out;
}

} // namespace oreslang::borrow_report
