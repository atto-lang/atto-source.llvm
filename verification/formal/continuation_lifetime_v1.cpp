// Finite ownership and conditional reclamation model. Not native refinement.
#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <iostream>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace {
constexpr int cap = 2, max_id = 4, max_gen = 3, max_aliases = 2;
using Ticket = std::pair<int, int>;
struct State {
    bool owner = true, closed = false;
    int generation = 1, next_id = 1;
    std::vector<Ticket> pending, executing;
    std::array<int, max_id> aliases{};
    auto operator<=>(const State&) const = default;
};
enum class Op { reg, advance, close, destroy, cancel, claim, retire, drop, copy };
using Edge = std::pair<Op, State>;
void require(bool ok, const char* detail) {
    if (!ok) throw std::runtime_error(detail);
}
bool live(const State& s) { return s.owner || !s.executing.empty(); }
bool has_alias(const State& s) {
    return std::any_of(s.aliases.begin(), s.aliases.end(), [](int n) { return n != 0; });
}
bool reclaimed(const State& s) { return !live(s) && !has_alias(s); }
std::size_t rank(const State& s) {
    std::size_t n = static_cast<std::size_t>(s.owner) + s.executing.size();
    for (int a : s.aliases) n += static_cast<std::size_t>(a);
    return n;
}
std::vector<Edge> transitions(const State& s) {
    std::vector<Edge> out;
    if (s.owner && !s.closed) {
        if (s.pending.size() + s.executing.size() < cap && s.next_id < max_id) {
            State t = s;
            t.pending.emplace_back(s.next_id, s.generation);
            ++t.aliases[static_cast<std::size_t>(s.next_id - 1)]; ++t.next_id;
            out.emplace_back(Op::reg, std::move(t));
        }
        if (s.executing.empty() && s.generation < max_gen) {
            State t = s; ++t.generation; t.pending.clear();
            out.emplace_back(Op::advance, std::move(t));
        }
        State t = s; t.closed = true; t.pending.clear();
        out.emplace_back(Op::close, std::move(t));
    }
    if (s.owner) {
        State t = s; t.owner = false; t.closed = true; t.pending.clear();
        out.emplace_back(Op::destroy, std::move(t));
    }
    for (const auto& ticket : s.pending) {
        if (s.aliases[static_cast<std::size_t>(ticket.first - 1)] == 0) continue;
        State t = s; std::erase(t.pending, ticket);
        out.emplace_back(Op::cancel, t);
        if (s.owner && !s.closed) {
            t.executing.push_back(ticket); out.emplace_back(Op::claim, std::move(t));
        }
    }
    for (const auto& ticket : s.executing) {
        State t = s; std::erase(t.executing, ticket);
        out.emplace_back(Op::retire, std::move(t));
    }
    for (std::size_t i = 0; i < s.aliases.size(); ++i) {
        if (s.aliases[i] == 0) continue;
        State t = s; --t.aliases[i]; out.emplace_back(Op::drop, std::move(t));
        if (s.aliases[i] < max_aliases) {
            t = s; ++t.aliases[i]; out.emplace_back(Op::copy, std::move(t));
        }
    }
    return out;
}
void check(const State& s) {
    require(s.generation >= 1 && s.generation <= max_gen && s.next_id >= 1 && s.next_id <= max_id, "identity domain");
    require(s.pending.size() + s.executing.size() <= cap, "capacity");
    std::set<int> ids;
    for (const auto* tickets : {&s.pending, &s.executing}) {
        for (const auto& [i, g] : *tickets) {
            require(i > 0 && i < s.next_id && g == s.generation, "ticket domain");
            require(ids.insert(i).second, "duplicate identity");
        }
    }
    for (std::size_t i = 0; i < s.aliases.size(); ++i) {
        const auto n = s.aliases[i];
        require(n >= 0 && n <= max_aliases && (n == 0 || i + 1 < static_cast<std::size_t>(s.next_id)), "alias domain");
    }
    require(!s.closed || s.pending.empty(), "closed pending");
    require(s.owner || s.closed, "destroyed but open");
    require(!reclaimed(s) || ids.empty(), "reclaimed live ticket");
}
void verify(bool lifetime, bool progress) {
    const State initial;
    std::set<State> seen{initial}; std::vector<State> todo{initial};
    std::map<State, std::set<State>> reverse;
    std::size_t edges = 0, release_edges = 0, retained = 0, weak_only = 0, fully_reclaimed = 0;
    std::set<int> controls;
    for (std::size_t i = 0; i < todo.size(); ++i) {
        const State s = todo[i]; // queue growth must not invalidate this state
        check(s);
        retained += !s.owner && !s.executing.empty();
        weak_only += !live(s) && has_alias(s);
        fully_reclaimed += reclaimed(s);
        // Reachable witnesses against the four deliberately wrong predicates.
        if (!s.owner && !s.executing.empty()) controls.insert(1);
        if (!live(s) && has_alias(s)) controls.insert(2);
        if (s.pending.size() < cap && s.pending.size() + s.executing.size() == cap) controls.insert(3);
        if (s.closed && s.owner && s.executing.empty()) controls.insert(4);
        require((rank(s) == 0) == reclaimed(s), "terminal rank");
        for (const auto& [op, t] : transitions(s)) {
            check(t);
            require(t.next_id >= s.next_id && t.generation >= s.generation, "identity monotonicity");
            require(!s.closed || t.closed, "reopened");
            require(!reclaimed(s) || reclaimed(t), "reclaimed resurrection");
            require(op != Op::advance || s.executing.empty(), "advance with execution");
            require(op != Op::retire || t.executing.size() + 1 == s.executing.size(), "retirement count");
            require(op != Op::claim || t.pending.size() + t.executing.size() == s.pending.size() + s.executing.size(), "claim count");
            require(op == Op::claim || op == Op::retire || t.executing == s.executing, "physical loan changed");
            require(rank(t) + 1 >= rank(s), "rank jump");
            if (op == Op::destroy || op == Op::retire || op == Op::drop) {
                require(rank(t) + 1 == rank(s), "release rank");
                reverse[t].insert(s); ++release_edges;
            }
            ++edges;
            if (seen.insert(t).second) todo.push_back(t);
        }
    }
    require(retained && weak_only && fully_reclaimed && controls.size() == 4, "missing reachability control");
    std::map<State, std::size_t> distance;
    std::vector<State> queue;
    for (const auto& s : seen) if (reclaimed(s)) { distance.emplace(s, 0); queue.push_back(s); }
    std::size_t max_releases = 0;
    for (std::size_t i = 0; i < queue.size(); ++i) {
        const State t = queue[i]; const auto d = distance.at(t);
        for (const auto& s : reverse[t]) {
            if (distance.emplace(s, d + 1).second) queue.push_back(s);
        }
    }
    require(distance.size() == seen.size(), "unreclaimable state");
    for (const auto& s : seen) {
        require(distance.at(s) == rank(s), "release path length mismatch");
        max_releases = std::max(max_releases, distance.at(s));
    }
    if (lifetime) std::cout << "CONTINUATION_LIFETIME_MODEL_PASS states=" << seen.size() << " edges=" << edges
        << " retained=" << retained << " weak_only=" << weak_only << " reclaimed=" << fully_reclaimed
        << " mutation_controls=" << controls.size() << '\n';
    if (progress) std::cout << "CONTINUATION_RECLAMATION_PROGRESS_PASS states=" << seen.size()
        << " release_edges=" << release_edges << " max_releases=" << max_releases << '\n';
}
} // namespace
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view mode(argv[1]);
    if (mode != "lifetime" && mode != "progress" && mode != "both") return 2;
    verify(mode != "progress", mode != "lifetime");
}
