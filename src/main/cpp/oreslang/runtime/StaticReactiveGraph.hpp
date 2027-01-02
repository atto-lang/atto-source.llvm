#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace atto::reactive {
// Single owner, append-only topology. Earlier indices always precede their
// dependents. Evaluation functions must be pure, bounded and non-throwing.
template<std::size_t Nodes, std::size_t Edges, class Version = std::uint64_t>
class StaticGraph final {
public:
    using Value = std::int64_t;
    using Eval = bool (*)(Value, Value, Value&) noexcept;
    enum class Status { ok, capacity, invalid, readonly_node, exhausted, evaluation, busy };
    // Handles borrow their graph and must never outlive it.
    template<bool Writable>
    class Handle final {
        friend class StaticGraph;
        const StaticGraph* owner = nullptr;
        std::size_t index = Nodes;
        Handle(const StaticGraph* g, std::size_t i) noexcept : owner(g), index(i) {}
    public:
        Handle() = default;
    };
    using Read = Handle<false>;
    using Write = Handle<true>;
    struct Change { Write target; Value value; };
private:
    static_assert(std::is_unsigned_v<Version> && !std::is_same_v<Version, bool>);
    struct Cell { Value value{}; Version version{}; };
    struct Op { Eval fn{}; std::size_t left{}, right{}; };
    std::array<Cell, Nodes> data_{}, staged_{};
    std::array<Op, Nodes> ops_{};
    std::size_t size_{}, edges_{};
    bool busy_{};
    bool valid(Read r) const noexcept { return r.owner == this && r.index < size_; }
    struct Guard {
        bool& busy;
        explicit Guard(bool& b) noexcept : busy(b) { busy = true; }
        ~Guard() { busy = false; }
    };
    static bool assign(Cell& cell, Value v) noexcept {
        if (cell.value == v) return true;
        if (cell.version == std::numeric_limits<Version>::max()) return false;
        cell = {v, static_cast<Version>(cell.version + 1)};
        return true;
    }
public:
    StaticGraph() = default;
    StaticGraph(const StaticGraph&) = delete;
    StaticGraph& operator=(const StaticGraph&) = delete;

    Status source(Value v, Read& r, Write& w) noexcept {
        if (busy_) return Status::busy;
        if (size_ == Nodes) return Status::capacity;
        data_[size_] = {v, 0};
        r = {this, size_};
        w = {this, size_++};
        return Status::ok;
    }
    Status derive(Read a, Read b, Eval fn, Read& out) noexcept {
        if (busy_) return Status::busy;
        if (!valid(a) || !valid(b) || !fn) return Status::invalid;
        const std::size_t cost = a.index == b.index ? 1 : 2;
        if (size_ == Nodes || Edges - edges_ < cost) return Status::capacity;
        Guard guard(busy_);
        Value value{};
        if (!fn(data_[a.index].value, data_[b.index].value, value)) return Status::evaluation;
        ops_[size_] = {fn, a.index, b.index};
        data_[size_] = {value, 0};
        edges_ += cost;
        out = {this, size_++};
        return Status::ok;
    }
    Status read(Read r, Value& value, Version& version) const noexcept {
        if (!valid(r)) return Status::invalid;
        value = data_[r.index].value;
        version = data_[r.index].version;
        return Status::ok;
    }
    // The caller needs both capabilities for the same cell. Block
    // reentrant graph mutations throughout user code, as in derive().
    using Transform = bool (*)(Value, Value&) noexcept;
    Status update(Read r, Write w, Transform fn) noexcept {
        if (busy_) return Status::busy;
        if (!valid(r) || w.owner != this || r.index != w.index || !fn)
            return Status::invalid;
        Value next{};
        {
            Guard guard(busy_);
            if (!fn(data_[r.index].value, next)) return Status::evaluation;
        }
        return commit(std::array<Change, 1>{{Change{w, next}}});
    }
    // Transactional snapshot publication. No callback observes partially
    // published state. Caller chooses the maximum write count at compile time.
    template<std::size_t Count>
    Status commit(const std::array<Change, Count>& changes) noexcept {
        if (busy_) return Status::busy;
        Guard guard(busy_);
        staged_ = data_;
        for (auto change : changes) {
            const auto w = change.target;
            if (w.owner != this || w.index >= size_) return Status::invalid;
            if (ops_[w.index].fn) return Status::readonly_node;
            if (!assign(staged_[w.index], change.value)) return Status::exhausted;
        }
        for (std::size_t i = 0; i < size_; ++i) {
            const auto op = ops_[i];
            if (!op.fn) continue;
            if (staged_[op.left].version == data_[op.left].version &&
                staged_[op.right].version == data_[op.right].version) continue;
            Value v{};
            if (!op.fn(staged_[op.left].value, staged_[op.right].value, v))
                return Status::evaluation;
            if (!assign(staged_[i], v)) return Status::exhausted;
        }
        data_ = staged_;
        return Status::ok;
    }
};
}
