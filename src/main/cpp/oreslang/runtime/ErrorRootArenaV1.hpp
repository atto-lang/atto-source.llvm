#pragma once
// Fixed-capacity synchronous root settlement candidate; no guest lowering.
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace atto::error_root_v1 {
inline std::uint64_t issue_arena() noexcept {
    static std::atomic<std::uint64_t> next_arena{1};
    auto n = next_arena.load(std::memory_order_relaxed);
    while (n != std::numeric_limits<std::uint64_t>::max()) {
        if (next_arena.compare_exchange_weak(n, n + 1, std::memory_order_relaxed)) return n;
    }
    return 0;
}
enum class Status { Ok, Bounds, Occupied, Exhausted, Foreign, Stale, GenerationExhausted, DuplicateRoot, PreservedRoot };
template<std::size_t C, std::size_t R> class Arena {
    static_assert(C > 0 && R > 0 && C <= 4096 && R <= 4096);
    using U = std::uint64_t;
    static constexpr U max = std::numeric_limits<U>::max();
    struct Cell { U generation{}, message{}; std::size_t refs{}; };
    struct Root { U generation{}, cell_generation{}; std::size_t cell{C}; };
public:
    class Token {
        friend class Arena;
        U domain_{}, generation_{};
        std::size_t root_{R};
        Token(U domain, U generation, std::size_t root) noexcept : domain_(domain), generation_(generation), root_(root) {}
    public:
        Token() = default;
    };
    struct Outcome { Status status; Token token{}; };
private:
    const U domain_{issue_arena()};
    std::array<Cell,C> cells_{};
    std::array<Root,R> roots_{};
    Status resolve(Token token, std::size_t& cell) const noexcept {
        if (!domain_ || token.domain_ != domain_) return Status::Foreign;
        if (token.root_ >= R) return Status::Bounds;
        const auto& root = roots_[token.root_];
        if (root.generation != token.generation_ || root.cell >= C) return Status::Stale;
        const auto& c = cells_[root.cell];
        if (!c.refs || c.generation != root.cell_generation) return Status::Stale;
        cell = root.cell; return Status::Ok;
    }
    Status destination(std::size_t dst) const noexcept {
        if (!domain_) return Status::GenerationExhausted;
        if (dst >= R) return Status::Bounds;
        if (roots_[dst].cell < C) return Status::Occupied;
        if (roots_[dst].generation == max) return Status::GenerationExhausted;
        return Status::Ok;
    }
    Token publish(std::size_t dst, std::size_t cell) noexcept {
        auto& root = roots_[dst];
        ++root.generation; root.cell = cell; root.cell_generation = cells_[cell].generation;
        return Token(domain_, root.generation, dst);
    }
    void retire(std::size_t root, std::size_t cell) noexcept {
        roots_[root].cell = C;
        if (--cells_[cell].refs == 0) cells_[cell].message = 0;
    }
    Status plan(std::span<const Token> cleanup, std::size_t preserve, std::array<std::size_t,R>& cells) const noexcept {
        if (cleanup.size() > R) return Status::Bounds;
        std::array<bool,R> seen{};
        for (std::size_t i = 0; i < cleanup.size(); ++i) {
            const auto token = cleanup[i];
            const auto status = resolve(token, cells[i]);
            if (status != Status::Ok) return status;
            if (token.root_ == preserve) return Status::PreservedRoot;
            if (seen[token.root_]) return Status::DuplicateRoot;
            seen[token.root_] = true;
        }
        return Status::Ok;
    }
    void apply(std::span<const Token> cleanup, const std::array<std::size_t,R>& cells) noexcept {
        for (auto i = cleanup.size(); i > 0; --i) retire(cleanup[i-1].root_, cells[i-1]);
    }
public:
    Arena() = default;
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;
    Arena(Arena&&) = delete;
    Arena& operator=(Arena&&) = delete;
    Outcome allocate(std::size_t dst, U message) noexcept {
        const auto status = destination(dst); if (status != Status::Ok) return {status};
        for (std::size_t i = 0; i < C; ++i) {
            auto& c = cells_[i];
            if (!c.refs && c.generation != max) {
                ++c.generation; c.message = message; c.refs = 1;
                return {Status::Ok, publish(dst,i)};
            }
        }
        return {Status::Exhausted};
    }
    Outcome pin(Token token, std::size_t dst) noexcept {
        std::size_t cell{}; auto status = resolve(token,cell);
        if (status != Status::Ok) return {status};
        status = destination(dst); if (status != Status::Ok) return {status};
        if (cells_[cell].refs >= R) return {Status::Exhausted};
        ++cells_[cell].refs; return {Status::Ok,publish(dst,cell)};
    }
    Status release(Token token) noexcept {
        std::size_t cell{}; const auto status = resolve(token,cell);
        if (status == Status::Ok) retire(token.root_,cell);
        return status;
    }
    Status release_scope(std::span<const Token> cleanup) noexcept {
        std::array<std::size_t,R> cells{}; const auto status = plan(cleanup,R,cells);
        if (status == Status::Ok) apply(cleanup,cells);
        return status;
    }
    Outcome settle_exit(Token token, std::size_t dst, std::span<const Token> cleanup) noexcept {
        std::size_t cell{}; auto status = resolve(token,cell);
        if (status != Status::Ok) return {status};
        status = destination(dst); if (status != Status::Ok) return {status};
        std::array<std::size_t,R> cells{}; status = plan(cleanup,token.root_,cells);
        if (status != Status::Ok) return {status};
        roots_[token.root_].cell = C;
        const auto result = publish(dst,cell);
        apply(cleanup,cells); return {Status::Ok,result};
    }
    Status message(Token token, U& out) const noexcept {
        std::size_t cell{}; const auto status = resolve(token,cell);
        if (status == Status::Ok) out = cells_[cell].message;
        return status;
    }
    Status same_identity(Token a, Token b, bool& out) const noexcept {
        std::size_t x{},y{}; auto status = resolve(a,x);
        if (status != Status::Ok) return status;
        status = resolve(b,y); if (status == Status::Ok) out = x == y;
        return status;
    }
    std::size_t live_cells() const noexcept {
        std::size_t n{}; for (const auto& c: cells_) if (c.refs) ++n; return n;
    }
};
} // namespace atto::error_root_v1
