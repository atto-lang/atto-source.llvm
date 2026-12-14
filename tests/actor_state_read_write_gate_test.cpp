#include "oreslang/runtime/ActorStateReadWriteGate.hpp"
#include "actor_state_terminal_matrix.hpp"

#include <atomic>
#include <array>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using oreslang::runtime::ActorStateReadWriteGate;
using Gate = ActorStateReadWriteGate;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("failed: " #x); } while (false)

// Independent FIFO oracle vs the real native gate. Exhaust 6^6 traces;
// each prefix is checked, including terminal cancellation and stale releases.
// Bounded sequential host check only, not guest execution or linearizability.
static void bounded_gate_differential() {
    struct Entry { Gate::Mode mode; bool live; bool granted; };
    constexpr unsigned alphabet = 6, depth = 6;
    constexpr unsigned traces = 46656;
    std::size_t checks = 0;
    for (unsigned code = 0; code < traces; ++code) {
        Gate gate;
        std::vector<Entry> entries;
        std::vector<Gate::Token> tokens;
        bool retired = false;
        auto active = [&](Gate::Mode mode) {
            return static_cast<std::size_t>(std::count_if(entries.begin(), entries.end(),
                [&](const Entry& e) { return e.live && e.granted && e.mode == mode; }));
        };
        auto promote = [&]() {
            std::vector<Gate::Token> wake;
            if (retired) return wake;
            for (std::size_t i = 0; i < entries.size(); ++i) {
                auto& e = entries[i];
                if (!e.live || e.granted) continue;
                if (active(Gate::Mode::Write) != 0 ||
                    (e.mode == Gate::Mode::Write && active(Gate::Mode::Read) != 0)) break;
                e.granted = true;
                wake.push_back(tokens[i]);
                if (e.mode == Gate::Mode::Write) break;
            }
            return wake;
        };
        unsigned cursor = code;
        for (unsigned step = 0; step < depth; ++step) {
            const unsigned op = cursor % alphabet;
            cursor /= alphabet;
            if (op < 2) {
                const auto mode = op == 0 ? Gate::Mode::Read : Gate::Mode::Write;
                if (retired) {
                    bool denied = false;
                    try { (void)gate.request(mode); }
                    catch (const std::logic_error&) { denied = true; }
                    CHECK(denied);
                } else {
                    const bool queued = std::any_of(entries.begin(), entries.end(),
                        [](const Entry& e) { return e.live && !e.granted; });
                    const bool granted = !queued && active(Gate::Mode::Write) == 0 &&
                        (mode == Gate::Mode::Read || active(Gate::Mode::Read) == 0);
                    const auto req = gate.request(mode);
                    CHECK((req.admission == Gate::Admission::acquired) == granted);
                    CHECK(std::find(tokens.begin(), tokens.end(), req.token) == tokens.end());
                    tokens.push_back(req.token);
                    entries.push_back({mode, true, granted});
                }
            } else if (op < 5) {
                const std::size_t i = op - 2;
                if (i >= tokens.size()) {
                    bool denied = false;
                    try { (void)gate.release(Gate::Token{}); }
                    catch (const std::invalid_argument&) { denied = true; }
                    CHECK(denied);
                } else {
                    std::vector<Gate::Token> expected;
                    if (!retired && entries[i].live) {
                        entries[i].live = false;
                        expected = promote();
                    }
                    CHECK(gate.release(tokens[i]) == expected);
                }
            } else {
                std::vector<Gate::Token> expected;
                if (!retired) {
                    for (bool granted : {true, false}) {
                        for (std::size_t i = 0; i < entries.size(); ++i) {
                            if (entries[i].live && entries[i].granted == granted)
                                expected.push_back(tokens[i]);
                        }
                    }
                }
                CHECK(gate.retire() == expected);
                retired = true;
                for (auto& e : entries) e.live = false;
            }
            CHECK(gate.active_readers() == active(Gate::Mode::Read));
            CHECK(gate.waiting() == static_cast<std::size_t>(std::count_if(
                entries.begin(), entries.end(), [](const Entry& e) { return e.live && !e.granted; })));
            for (std::size_t i = 0; i < tokens.size(); ++i) {
                for (auto mode : {Gate::Mode::Read, Gate::Mode::Write}) {
                    CHECK(gate.holds(tokens[i], mode) ==
                        (entries[i].live && entries[i].granted && entries[i].mode == mode));
                }
            }
            CHECK(active(Gate::Mode::Write) <= 1);
            CHECK(active(Gate::Mode::Write) == 0 || active(Gate::Mode::Read) == 0);
            ++checks;
        }
    }
    CHECK(checks == 279936);
    std::cout << "NATIVE_GATE_DIFFERENTIAL traces=" << traces << " transitions=" << checks << '\n';
}

int main() {
    bounded_gate_differential();
    check_actor_state_terminal_matrix();
    Gate gate;
    const auto a = gate.request(Gate::Mode::Read);
    const auto b = gate.request(Gate::Mode::Read);
    CHECK(a.admission == Gate::Admission::acquired);
    CHECK(b.admission == Gate::Admission::acquired);
    CHECK(gate.active_readers() == 2);

    const auto w = gate.request(Gate::Mode::Write);
    const auto c = gate.request(Gate::Mode::Read);
    CHECK(w.admission == Gate::Admission::queued);
    CHECK(c.admission == Gate::Admission::queued);
    CHECK(gate.waiting() == 2);
    CHECK(!gate.holds(w.token, Gate::Mode::Write));
    CHECK(gate.release(a.token).empty());
    CHECK(gate.active_readers() == 1);

    auto awakened = gate.release(b.token);
    CHECK(awakened.size() == 1 && awakened[0] == w.token);
    CHECK(gate.holds(w.token, Gate::Mode::Write));
    CHECK(!gate.holds(w.token, Gate::Mode::Read));
    CHECK(gate.active_readers() == 0);
    CHECK(gate.release(a.token).empty()); // double completion
    awakened = gate.release(w.token);
    CHECK(awakened.size() == 1 && awakened[0] == c.token);
    CHECK(gate.holds(c.token, Gate::Mode::Read));
    CHECK(gate.release(c.token).empty());

    // Writer cancellation unblocks queued readers even with an active reader.
    const auto keep = gate.request(Gate::Mode::Read);
    const auto cancelled = gate.request(Gate::Mode::Write);
    const auto queued1 = gate.request(Gate::Mode::Read);
    const auto queued2 = gate.request(Gate::Mode::Read);
    awakened = gate.release(cancelled.token);
    CHECK(awakened.size() == 2);
    CHECK(awakened[0] == queued1.token && awakened[1] == queued2.token);
    CHECK(gate.active_readers() == 3);
    CHECK(gate.release(cancelled.token).empty());
    CHECK(gate.release(keep.token).empty());
    CHECK(gate.release(queued1.token).empty());
    CHECK(gate.release(queued2.token).empty());

    // Writer FIFO priority: arriving readers never overtake a queued writer.
    {
        Gate ordered;
        auto first = ordered.request(Gate::Mode::Read);
        auto writer = ordered.request(Gate::Mode::Write);
        for (int i = 0; i < 128; ++i) {
            auto later = ordered.request(Gate::Mode::Read);
            CHECK(later.admission == Gate::Admission::queued);
        }
        auto admitted = ordered.release(first.token);
        CHECK(admitted.size() == 1 && admitted[0] == writer.token);
        CHECK(ordered.holds(writer.token, Gate::Mode::Write));
        admitted = ordered.release(writer.token);
        CHECK(admitted.size() == 128);
        CHECK(ordered.active_readers() == 128);
        auto all = ordered.retire();
        CHECK(all.size() == 128);
        CHECK(!ordered.holds(admitted.front(), Gate::Mode::Read));
    }

    // Active reader tickets have a hard cap independent of queued tickets.
    {
        Gate capped;
        std::vector<Gate::Token> admitted;
        admitted.reserve(Gate::max_active_readers);
        for (std::size_t i = 0; i < Gate::max_active_readers; ++i) {
            const auto result = capped.request(Gate::Mode::Read);
            CHECK(result.admission == Gate::Admission::acquired);
            admitted.push_back(result.token);
        }
        const auto overflow = capped.request(Gate::Mode::Read);
        CHECK(overflow.admission == Gate::Admission::queued);
        CHECK(capped.active_readers() == Gate::max_active_readers);
        const auto next = capped.release(admitted.front());
        CHECK(next.size() == 1 && next.front() == overflow.token);
        CHECK(capped.active_readers() == Gate::max_active_readers);
        CHECK(capped.retire().size() == Gate::max_active_readers);
    }

    // Invalid enum values cannot accidentally create a writer-less owner.
    {
        Gate strict;
        bool bad_mode = false;
        try { (void)strict.request(static_cast<Gate::Mode>(0xff)); }
        catch (const std::invalid_argument&) { bad_mode = true; }
        CHECK(bad_mode);
        CHECK(strict.active_readers() == 0);
        CHECK(strict.waiting() == 0);
    }

    // Distinct gate scopes cannot release one another's tickets.
    Gate other;
    const auto foreign = other.request(Gate::Mode::Write);
    bool rejected = false;
    try { (void)gate.release(foreign.token); }
    catch (const std::invalid_argument&) { rejected = true; }
    CHECK(rejected);
    CHECK(other.holds(foreign.token, Gate::Mode::Write));
    CHECK(other.release(foreign.token).empty());

    // Readers are admitted without a guest-visible OS-lock wait.
    std::vector<std::thread> threads;
    std::vector<Gate::Request> reads(16);
    for (std::size_t i = 0; i < reads.size(); ++i) {
        threads.emplace_back([&gate, &reads, i] {
            reads[i] = gate.request(Gate::Mode::Read);
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(gate.active_readers() == reads.size());
    for (const auto& request : reads) {
        CHECK(request.admission == Gate::Admission::acquired);
        CHECK(gate.release(request.token).empty());
    }

    // Concurrency stress: queued cancellation may race a release/handoff.
    // Every one-shot token must reach a terminal state without a stuck owner.
    {
        Gate race;
        std::atomic<int> errors{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&, t] {
                for (int i = 0; i < 256; ++i) {
                    try {
                        const auto mode = (i + t) % 3 == 0
                                ? Gate::Mode::Write : Gate::Mode::Read;
                        auto req = race.request(mode);
                        // This is either normal release or a queued cancel.
                        // The other thread may hand off a ticket meanwhile.
                        (void)race.release(req.token);
                    } catch (...) {
                        errors.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }
        for (auto& worker : workers) worker.join();
        CHECK(errors.load(std::memory_order_relaxed) == 0);
        CHECK(race.waiting() == 0);
        CHECK(race.active_readers() == 0);
        CHECK(race.retire().empty());
    }

    const auto terminal = gate.request(Gate::Mode::Read);
    const auto terminal_writer = gate.request(Gate::Mode::Write);
    const auto terminal_reader = gate.request(Gate::Mode::Read);
    const auto revoked = gate.retire();
    CHECK(revoked.size() == 3);
    CHECK(revoked[0] == terminal.token);
    CHECK(revoked[1] == terminal_writer.token);
    CHECK(revoked[2] == terminal_reader.token);
    CHECK(gate.retire().empty()); // idempotent
    CHECK(!gate.holds(terminal.token, Gate::Mode::Read));
    CHECK(gate.release(terminal.token).empty());
    CHECK(gate.release(terminal_writer.token).empty());
    rejected = false;
    try { (void)gate.request(Gate::Mode::Read); }
    catch (const std::logic_error&) { rejected = true; }
    CHECK(rejected);
    return 0;
}
