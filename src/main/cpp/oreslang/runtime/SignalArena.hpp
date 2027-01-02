#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>

namespace atto::reactive {

// Single-owner storage for noncopyable signal payloads. The arena must
// outlive all calls. Handles are interpreted only by the issuing arena.
// A visitor may inspect a payload only for the duration of the call.
template<class T, std::size_t N, class Epoch = std::uint64_t>
class SignalArena final {
    static_assert(std::is_unsigned_v<Epoch> && !std::is_same_v<Epoch, bool>);
    static_assert(std::is_nothrow_move_constructible_v<T>);
    static_assert(std::is_nothrow_destructible_v<T>);

    enum class State { free, busy, live, closing, retired };
    struct Cell {
        std::optional<T> value;
        Epoch generation{1};
        std::size_t readers{};
        State state{State::free};
    };
    std::array<Cell, N> cells_{};
    bool shutting_down_{};

    static void reclaim(Cell& c) noexcept {
        // Block re-entry through user destructors before releasing storage.
        c.state = State::busy;
        c.value.reset();
        if (c.generation == std::numeric_limits<Epoch>::max()) {
            c.state = State::retired;
        } else {
            ++c.generation;
            c.state = State::free;
        }
    }
    struct Loan {
        Cell& cell;
        ~Loan() {
            if (--cell.readers == 0 && cell.state == State::closing)
                reclaim(cell);
        }
    };

public:
    enum class Status { ok, invalid, busy, full };
    template<unsigned Rights> class Handle final {
        friend class SignalArena;
        const SignalArena* arena_{};
        std::size_t index_{N};
        Epoch generation_{};
        Handle(const SignalArena* a, std::size_t i, Epoch g) noexcept
            : arena_(a), index_(i), generation_(g) {}
    public:
        Handle() = default;
    };
    using Read = Handle<1>;
    using Write = Handle<2>;
    using Owner = Handle<3>;

private:
    template<unsigned R> Cell* lookup(Handle<R> h) noexcept {
        if (shutting_down_ || h.arena_ != this || h.index_ >= N) return nullptr;
        auto& c = cells_[h.index_];
        return c.state == State::live && c.generation == h.generation_ ? &c : nullptr;
    }

public:
    SignalArena() = default;
    SignalArena(const SignalArena&) = delete;
    SignalArena& operator=(const SignalArena&) = delete;
    ~SignalArena() {
        shutting_down_ = true;
        for (auto& c : cells_) c.value.reset();
    }

    // Failure leaves both the candidate and the output handle unchanged.
    Status create(T&& candidate, Owner& out) noexcept {
        if (shutting_down_) return Status::invalid;
        for (std::size_t i = 0; i < N; ++i) {
            auto& c = cells_[i];
            if (c.state != State::free) continue;
            c.state = State::busy;
            c.value.emplace(std::move(candidate));
            c.state = State::live;
            out = Owner(this, i, c.generation);
            return Status::ok;
        }
        return Status::full;
    }
    Read read_only(Owner h) noexcept {
        return lookup(h) ? Read(this, h.index_, h.generation_) : Read{};
    }
    Write write_only(Owner h) noexcept {
        return lookup(h) ? Write(this, h.index_, h.generation_) : Write{};
    }
    template<class Visitor> Status with_read(Read h, Visitor&& visit) {
        static_assert(std::is_same_v<void, std::invoke_result_t<Visitor, const T&>>);
        auto* c = lookup(h);
        if (!c) return Status::invalid;
        if (c->readers == std::numeric_limits<std::size_t>::max()) return Status::busy;
        ++c->readers;
        Loan loan{*c};
        std::forward<Visitor>(visit)(std::as_const(*c->value));
        return Status::ok;
    }
    Status set(Write h, T&& candidate) noexcept {
        auto* c = lookup(h);
        if (!c) return Status::invalid;
        if (c->readers) return Status::busy;
        c->state = State::busy;
        c->value.emplace(std::move(candidate));
        c->state = State::live;
        return Status::ok;
    }
    Status release(Owner h) noexcept {
        auto* c = lookup(h);
        if (!c) return Status::invalid;
        c->state = State::closing;
        if (!c->readers) reclaim(*c);
        return Status::ok;
    }
};
}
