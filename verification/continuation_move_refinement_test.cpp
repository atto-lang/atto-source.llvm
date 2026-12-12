// Bounded refinement of move-only execution loan ownership. Not a thread or GC proof.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"

#include <array>
#include <compare>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <map>
#include <memory_resource>
#include <optional>
#include <type_traits>
#include <vector>

namespace {
using Fence = oreslang::runtime::NativeSelectContinuationFence<1>;
using Execution = Fence::Execution;
static_assert(!std::is_copy_constructible_v<Execution>);
static_assert(!std::is_copy_assignable_v<Execution>);
static_assert(std::is_nothrow_move_constructible_v<Execution>);
static_assert(std::is_nothrow_move_assignable_v<Execution>);

void require(bool ok) {
    if (!ok) std::abort();
}

struct Resource final : std::pmr::memory_resource {
    alignas(std::max_align_t) std::array<std::byte, 4096> storage{};
    std::pmr::monotonic_buffer_resource pool{
        storage.data(), storage.size(), std::pmr::null_memory_resource()};
    unsigned allocations = 0, releases = 0;
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        auto* p = pool.allocate(bytes, alignment);
        ++allocations;
        return p;
    }
    void do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override {
        ++releases;
        pool.deallocate(p, bytes, alignment);
    }
    bool do_is_equal(const std::pmr::memory_resource& rhs) const noexcept override {
        return this == &rhs;
    }
};

// The abstract state stores unique loan identities, not native counter values.
enum class Owner { open, closed, destroyed };
struct Model {
    std::array<Owner, 2> owners{Owner::open, Owner::open};
    std::array<bool, 2> weak{true, true};
    std::array<unsigned, 3> handles{1, 2, 0};
    auto operator<=>(const Model&) const = default;
    unsigned loans(unsigned i) const {
        unsigned n = 0;
        for (auto h : handles) n += h == i + 1;
        return n;
    }
    bool reclaimed(unsigned i) const {
        return owners[i] == Owner::destroyed && loans(i) == 0 && !weak[i];
    }
};

enum class Op { move, construct, retire, close_owner, destroy_owner, drop_weak };
struct Action { Op op; unsigned a; unsigned b = 0; };

Model transition(Model m, Action a) {
    switch (a.op) {
    case Op::move:
    case Op::construct:
        if (a.a != a.b) {
            m.handles[a.b] = m.handles[a.a];
            m.handles[a.a] = 0;
        }
        break;
    case Op::retire: m.handles[a.a] = 0; break;
    case Op::close_owner:
        if (m.owners[a.a] == Owner::open) m.owners[a.a] = Owner::closed;
        break;
    case Op::destroy_owner: m.owners[a.a] = Owner::destroyed; break;
    case Op::drop_weak: m.weak[a.a] = false; break;
    }
    return m;
}

std::vector<Action> actions(const Model& m) {
    std::vector<Action> a;
    for (unsigned i = 0; i < 3; ++i) {
        a.push_back({Op::retire, i});
        for (unsigned j = 0; j < 3; ++j) {
            a.push_back({Op::move, i, j});
            if (i != j) a.push_back({Op::construct, i, j});
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (m.owners[i] != Owner::destroyed) {
            a.push_back({Op::close_owner, i});
            a.push_back({Op::destroy_owner, i});
        }
        a.push_back({Op::drop_weak, i});
    }
    return a;
}

struct Replay {
    std::array<Resource, 2> resources;
    std::array<std::optional<Fence>, 2> owners;
    std::array<Fence::Ticket, 2> weak;
    std::array<Execution, 3> handles;
    Model model;
    Replay() {
        for (unsigned i = 0; i < 2; ++i) {
            const auto generation = 11 + i;
            owners[i].emplace(std::allocator_arg,
                std::pmr::polymorphic_allocator<std::byte>(&resources[i]), generation);
            weak[i] = owners[i]->register_continuation(generation);
            handles[i] = owners[i]->try_claim(weak[i]);
        }
        verify();
    }
    void verify() {
        for (unsigned i = 0; i < 2; ++i) {
            require(model.loans(i) <= 1);
            require(bool(owners[i]) == (model.owners[i] != Owner::destroyed));
            if (owners[i]) {
                require(owners[i]->generation() == 11 + i);
                require(owners[i]->executing() == model.loans(i));
                require(owners[i]->pending_tickets() == 0);
                require(owners[i]->closed() == (model.owners[i] == Owner::closed));
                require(owners[i]->retirement_ready() ==
                    (model.owners[i] == Owner::closed && model.loans(i) == 0));
                require(!owners[i]->try_claim(weak[i]).valid());
            }
            require(!weak[i].active());
            require(resources[i].allocations == 1);
            require(resources[i].releases == unsigned(model.reclaimed(i)));
        }
        for (unsigned i = 0; i < 3; ++i) {
            require(handles[i].valid() == (model.handles[i] != 0));
            require(handles[i].generation() ==
                (model.handles[i] ? 10 + model.handles[i] : 0));
        }
    }
    void step(Action a) {
        const auto old = model;
        switch (a.op) {
        case Op::move: {
            auto* source = &handles[a.a];
            handles[a.b] = std::move(*source);
            break;
        }
        case Op::construct: {
            Execution temporary(std::move(handles[a.a]));
            require(!handles[a.a].valid());
            require(temporary.valid() == (old.handles[a.a] != 0));
            handles[a.b] = std::move(temporary);
            require(!temporary.valid());
            break;
        }
        case Op::retire:
            require(handles[a.a].close() == (old.handles[a.a] != 0));
            require(!handles[a.a].close());
            break;
        case Op::close_owner:
            require(owners[a.a]->close() == (old.owners[a.a] == Owner::open));
            break;
        case Op::destroy_owner: owners[a.a].reset(); break;
        case Op::drop_weak: weak[a.a] = {}; break;
        }
        model = transition(old, a);
        verify();
    }
};
}

int main() {
    std::map<Model, std::vector<Action>> paths{{Model{}, {}}};
    std::deque<Model> todo{Model{}};
    std::size_t edges = 0, overwrites = 0, self_moves = 0, reclaimed = 0;
    while (!todo.empty()) {
        const auto state = todo.front();
        todo.pop_front();
        const auto path = paths.at(state);
        reclaimed += state.reclaimed(0) && state.reclaimed(1);
        for (auto a : actions(state)) {
            Replay run;
            for (auto prior : path) run.step(prior);
            require(run.model == state);
            run.step(a);
            ++edges;
            if (a.op == Op::move || a.op == Op::construct) {
                self_moves += a.a == a.b && state.handles[a.a] != 0;
                overwrites += a.a != a.b && state.handles[a.a] != 0 &&
                    state.handles[a.b] != 0;
            }
            auto extended = path;
            extended.push_back(a);
            if (paths.emplace(run.model, std::move(extended)).second)
                todo.push_back(run.model);
        }
    }
    // All 13 unique partial placements of two loans, nine owner combinations,
    // and four weak-reference combinations are reachable.
    require(paths.size() == 13 * 9 * 4);
    require(overwrites > 0 && self_moves > 0 && reclaimed == 1);
    std::cout << "CONTINUATION_MOVE_REFINEMENT_PASS states=" << paths.size()
              << " edges=" << edges << " cross_owner_overwrites=" << overwrites
              << " live_self_moves=" << self_moves << " reclaimed=" << reclaimed << '\n';
}
