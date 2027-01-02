#pragma once

// atto.tool-hooks.v1 coverage sites for one closed native source.
//
// Numbers functions, statements and branch arms exactly like atto-source.rs
// and atto-source.cranelift, so one source has one set of site keys:
//   function entry  <name>/<arity>
//   statement       <fn>/site/<n>
//   if / else arm   <fn>/g<n>
//   missing else    <fn>/coverage/<event>
// Events are counted in check order: entry, each statement before its parts,
// an arm after its body, a missing else after every arm.
//
// The parser desugars elif, guard and return guards, so the plan is checked
// against the source tokens. Any statement or control keyword that it cannot
// account for fails with E_COVERAGE_UNSUPPORTED; nothing is approximated.
#include "oreslang/frontend/Parser.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace oreslang::coverage_v1 {

struct Site {
    std::string key, kind, symbol;
    std::size_t line = 0, column = 0;
};

[[noreturn]] inline void unsupported(const std::string& what) {
    throw std::runtime_error("E_COVERAGE_UNSUPPORTED: " + what);
}

class Planner {
public:
    Planner(Program& program, std::string_view source) : program_(program), source_(source) {
        tokenize();
        lines_.push_back(0);
        for (std::size_t i = 0; i < source.size(); ++i)
            if (source[i] == '\n') lines_.push_back(i + 1);
    }

    // Returns the sites in map order (sorted by key) and stores each counter
    // index in the syntax tree.
    std::vector<Site> plan() {
        admit_program();
        for (auto& fn : program_.functions) function(fn);
        for (const auto& [offset, word] : words_)
            if (control(word) && !claimed_.count(offset))
                unsupported("'" + word + "' at line " + std::to_string(position(offset).first) +
                            " has no coverage lowering");
        return sort_sites();
    }

private:
    Program& program_;
    std::string_view source_;
    std::map<std::size_t, std::string> words_; // every token, by byte offset
    std::set<std::size_t> claimed_;
    std::vector<std::size_t> lines_;
    std::vector<Site> sites_;
    std::vector<std::uint32_t*> owners_;
    std::string fn_;
    std::size_t statements_ = 0, guards_ = 0, events_ = 0, last_ = 0;

    static bool word_char(char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$' ||
               static_cast<unsigned char>(c) >= 0x80;
    }

    void tokenize() {
        for (std::size_t i = 0; i < source_.size();) {
            const char c = source_[i];
            if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
            if (source_.substr(i, 2) == "//") {
                while (i < source_.size() && source_[i] != '\n') ++i;
                continue;
            }
            if (source_.substr(i, 2) == "/*") {
                const auto end = source_.find("*/", i + 2);
                i = end == std::string_view::npos ? source_.size() : end + 2;
                continue;
            }
            std::size_t end = i + 1;
            if (c == '"' || c == '\'' || c == '`') {
                while (end < source_.size() && source_[end] != c) end += source_[end] == '\\' ? 2 : 1;
                end = std::min(end + 1, source_.size());
                words_.emplace(i, "\"");
            } else {
                if (word_char(c)) while (end < source_.size() && word_char(source_[end])) ++end;
                words_.emplace(i, std::string(source_.substr(i, end - i)));
            }
            i = end;
        }
    }

    // Keywords that begin or continue a statement. '^' is also an operator,
    // so it counts only where a statement can start.
    bool control(const std::string& word) const {
        static const std::set<std::string> words = {
            "return", "if", "ifnot", "unless", "elif", "elseif", "else", "guard", "while", "for",
            "loop", "break", "continue", "defer", "try", "catch", "finally", "throw", "raise",
            "panic", "match", "switch", "val", "let", "const", "await", "spawn", "yield", "recover"};
        return words.count(word) != 0;
    }

    std::pair<std::size_t, std::size_t> position(std::size_t offset) const {
        const auto next = std::upper_bound(lines_.begin(), lines_.end(), offset);
        const auto start = *(next - 1);
        std::size_t column = 1; // in characters, not bytes
        for (std::size_t i = start; i < offset; ++i)
            if ((static_cast<unsigned char>(source_[i]) & 0xc0) != 0x80) ++column;
        return {static_cast<std::size_t>(next - lines_.begin()), column};
    }

    const std::string& word(std::size_t offset) const {
        const auto found = words_.find(offset);
        if (found == words_.end()) unsupported("a statement has no source token of its own");
        return found->second;
    }

    const std::string& before(std::size_t offset) const {
        static const std::string none;
        const auto found = words_.find(offset);
        return found == words_.end() || found == words_.begin() ? none : std::prev(found)->second;
    }

    void hit(std::uint32_t& owner, std::string key, const char* kind, std::size_t offset) {
        const auto [line, column] = position(offset);
        owners_.push_back(&owner);
        sites_.push_back({std::move(key), kind, fn_, line, column});
        ++events_;
    }

    // Statements are planned in source order; anything else means the parser
    // moved code, and the ordinals would not be the source's.
    void statement_site(std::uint32_t& owner, std::size_t offset) {
        (void)word(offset);
        if (offset <= last_ || !claimed_.insert(offset).second)
            unsupported("statements out of source order");
        last_ = offset;
        hit(owner, fn_ + "/site/" + std::to_string(statements_++), "region", offset);
    }

    void arm(std::uint32_t& owner, std::vector<Statement>& body, std::size_t offset) {
        const auto guard = guards_++;
        for (auto& stmt : body) statement(stmt);
        hit(owner, fn_ + "/g" + std::to_string(guard), "branch", offset);
    }

    void missing_else(std::uint32_t& owner, std::size_t offset) {
        hit(owner, fn_ + "/coverage/" + std::to_string(events_), "branch", offset);
    }

    // Where an arm points, as in atto-source.rs: the condition's outermost
    // operator, its parenthesis when that encloses all of it, or the keyword
    // that negates it.
    std::size_t condition_start(std::size_t keyword, const Expression& condition) const {
        auto at = words_.find(keyword);
        if (at->second != "if" && at->second != "elif") return keyword;
        if (++at == words_.end() || at->second != "(") return condition.offset;
        const auto open = at->first;
        for (std::size_t depth = 0; at != words_.end(); ++at) {
            if (at->second == "(") ++depth;
            else if (at->second == ")" && --depth == 0) break;
        }
        if (at == words_.end() || ++at == words_.end()) return condition.offset;
        const auto& next = at->second;
        return next == "{" || next == "then" || next == "do" || next == ";" ? open : condition.offset;
    }

    // `head` is the whole chain's if, `keyword` this arm's if or elif; an elif is a nested conditional here.
    void arms(Statement& stmt, std::size_t head, std::size_t keyword) {
        if (!stmt.condition) unsupported("legacy equality branch");
        arm(stmt.coverage_then, stmt.then_statements, condition_start(keyword, *stmt.condition));
        auto& rest = stmt.else_statements;
        if (rest.empty()) {
            missing_else(stmt.coverage_else, head);
            return;
        }
        auto& first = rest.front();
        if (rest.size() == 1 && first.kind == Statement::Kind::Conditional &&
                word(first.offset) == "elif") {
            claimed_.insert(first.offset);
            arms(first, head, first.offset);
            return;
        }
        // The nearest unclaimed else before the arm opens it.
        const auto body = rest.front().offset;
        auto at = words_.lower_bound(body);
        while (at != words_.begin() && (--at)->first > last_)
            if (at->second == "else") break;
        if (at->second != "else" || !claimed_.insert(at->first).second)
            unsupported("an else arm without its keyword");
        if (std::next(at)->first == body && word(body) == "if")
            unsupported("'else if'; use elif or else { if ... }");
        arm(stmt.coverage_else, rest, head);
    }

    void statement(Statement& stmt) {
        using Kind = Statement::Kind;
        switch (stmt.kind) {
            case Kind::ScopedLocal:
                local_name(*stmt.branch_local);
                [[fallthrough]];
            case Kind::Call:
            case Kind::FieldWrite:
            case Kind::ScalarWrite:
            case Kind::Return:
            case Kind::Break:
            case Kind::Continue:
                statement_site(stmt.coverage_site, stmt.offset);
                return;
            case Kind::Conditional: {
                const bool prefixed = word(stmt.offset) == "do";
                const auto keyword = std::next(words_.find(stmt.offset));
                if (keyword == words_.end()) unsupported("an unfinished branch");
                const auto& head = prefixed ? keyword->second : word(stmt.offset);
                if (head != "if" && head != "ifnot" && head != "unless" && head != "guard")
                    unsupported("a branch written as '" + head + "'");
                const auto start = prefixed ? keyword->first : stmt.offset;
                statement_site(stmt.coverage_site, start);
                arms(stmt, start, start);
                return;
            }
            case Kind::Loop:
                statement_site(stmt.coverage_site, stmt.offset);
                for (auto& inner : loop_body(stmt)) statement(inner);
                return;
            case Kind::ForEach:
                statement_site(stmt.coverage_site, stmt.offset);
                claim_binding(stmt.offset);
                ++guards_;
                for (auto& inner : stmt.then_statements) statement(inner);
                return;
            case Kind::ForIndex: {
                statement_site(stmt.coverage_site, stmt.offset);
                const auto [init, update] = for_header(stmt.offset);
                statement_site(stmt.branch_local->coverage_site, init);
                ++guards_;
                for (auto& inner : stmt.then_statements) statement(inner);
                // The update clause is numbered after the body it precedes.
                const auto resume = last_;
                last_ = 0;
                statement_site(stmt.coverage_else, update);
                last_ = resume;
                return;
            }
            default:
                unsupported("defer, telemetry, throw and array commit statements");
        }
    }

    // A leading effect statement (a print, an array write) is stored as a local
    // named $effect<n> at its own offset. Any other generated local is a rewrite.
    static void local_name(const LocalBinding& local) {
        if (local.name.find('$') != std::string::npos && local.name.rfind("$effect", 0) != 0)
            unsupported("a compiler-made local");
    }

    // `while c body` arrives as `loop { if c body else break; }`. The hidden
    // branch has no sites, but its condition takes a guard number.
    std::vector<Statement>& loop_body(Statement& loop) {
        const auto& head = word(loop.offset);
        if (head == "loop") return loop.then_statements;
        auto& body = loop.then_statements;
        if (head != "while" || body.size() != 1 || body[0].offset != loop.offset ||
                body[0].kind != Statement::Kind::Conditional ||
                body[0].else_statements.size() != 1 ||
                body[0].else_statements[0].kind != Statement::Kind::Break)
            unsupported("a rewritten loop");
        ++guards_;
        return body[0].then_statements;
    }

    void claim_binding(std::size_t loop) {
        auto at = words_.find(loop);
        std::advance(at, 2); // for (
        claimed_.insert(at->first);
    }

    // Offsets of the initializer and the update in `for (init; cond; update)`.
    std::pair<std::size_t, std::size_t> for_header(std::size_t loop) const {
        auto at = words_.find(loop);
        if (at == words_.end() || std::next(at) == words_.end() || std::next(at)->second != "(")
            unsupported("a loop header without parentheses");
        std::advance(at, 2);
        const auto init = at->first;
        std::size_t depth = 1, semicolons = 0;
        for (; at != words_.end() && depth; ++at) {
            if (at->second == "(") ++depth;
            else if (at->second == ")") --depth;
            else if (at->second == ";" && depth == 1 && ++semicolons == 2)
                return {init, std::next(at)->first};
        }
        unsupported("a loop header without an update");
    }

    std::size_t name_offset(const Function& fn) const {
        for (auto at = words_.lower_bound(fn.offset); at != words_.end() && at->second != "{"; ++at)
            if (at->second == fn.name) return at->first;
        unsupported("a function without its name in the source");
    }

    void function(Function& fn) {
        if (fn.name.find_first_of("$.") != std::string::npos || !fn.generic_parameters.empty() ||
                !fn.method_owner.empty() || fn.native_internal || fn.foreign_import ||
                !fn.c_export_u32_symbol.empty())
            unsupported("generated, generic, method, imported or foreign functions");
        if (fn.scalar_while || fn.bounded_actor_churn || !fn.actor_spawns.empty() ||
                !fn.source_tasks.empty() || !fn.actor_task_await_name.empty() ||
                !fn.future_pipelines.empty() || fn.async_source_i64 ||
                !fn.ready_await_actor.empty() || !fn.done_await_actor.empty() ||
                !fn.ready_future_name.empty() || !fn.actor_sends.empty() ||
                !fn.actor_stops.empty() || !fn.actor_actions.empty() ||
                !fn.actor_field_writes.empty())
            unsupported("actors, tasks and futures");
        if (fn.caught_throw_value || !fn.caught_throw_defers.empty())
            unsupported("throw and catch");
        fn_ = fn.name + "/" + std::to_string(fn.parameters.size());
        statements_ = guards_ = events_ = 0;
        hit(fn.coverage_entry, fn_, "function", name_offset(fn));
        for (auto& local : fn.locals) {
            local_name(local);
            statement_site(local.coverage_site, local.offset);
        }
        for (auto& stmt : fn.statements) statement(stmt);
        for (auto& guard : fn.early_returns) {
            if (!guard.condition || guard.return_on_false) unsupported("a legacy return guard");
            statement_site(guard.coverage_site, guard.offset);
            const auto ordinal = guards_++;
            statement_site(guard.coverage_return, guard.return_offset);
            hit(guard.coverage_then, fn_ + "/g" + std::to_string(ordinal), "branch",
                condition_start(guard.offset, *guard.condition));
            missing_else(guard.coverage_else, guard.offset);
        }
        if (fn.has_terminal_return) statement_site(fn.coverage_return, fn.return_offset);
        else if (fn.result) unsupported("a result without a return statement");
    }

    void admit_program() const {
        const auto& p = program_;
        if (p.functions.empty()) unsupported("a source without functions");
        if (!p.actors.empty() || !p.classes.empty() || !p.imports.empty() ||
                !p.namespace_imports.empty() || !p.module.empty() || !p.namespace_name.empty() ||
                !p.generators.empty() || !p.cooperative_loops.empty() || !p.protocols.empty() ||
                !p.protocol_actors.empty() || p.protocol_guest || p.native_continuation ||
                p.pointer_int_plan || p.inverted_main || !p.inverted_structs.empty() ||
                !p.contracts.empty() || !p.conforms.empty())
            unsupported("actors, classes, modules, imports, generators and contracts");
    }

    std::vector<Site> sort_sites() {
        std::vector<std::size_t> order(sites_.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(),
                  [&](std::size_t a, std::size_t b) { return sites_[a].key < sites_[b].key; });
        std::vector<Site> sorted;
        for (std::size_t i = 0; i < order.size(); ++i) {
            if (i && sites_[order[i]].key == sorted.back().key)
                throw std::runtime_error("E_COVERAGE_INVENTORY: duplicate site (compiler bug)");
            *owners_[order[i]] = static_cast<std::uint32_t>(i);
            sorted.push_back(std::move(sites_[order[i]]));
        }
        return sorted;
    }
};

} // namespace oreslang::coverage_v1
