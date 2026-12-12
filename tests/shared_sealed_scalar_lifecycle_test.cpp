#include "oreslang/runtime/ActorStateReadWriteGate.hpp"
#include "oreslang/runtime/ActorOwnedScalarState.hpp"
#include <array>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>
using Gate = oreslang::runtime::ActorStateReadWriteGate;
using State = oreslang::ActorOwnedScalarState;
using namespace oreslang;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("failed: " #x); } while (false)

struct Trace { std::string id; std::vector<std::string> ops, expected; };
static std::vector<std::string> split(const std::string& text, char separator) {
    std::istringstream stream(text);
    std::vector<std::string> result;
    std::string item;
    while (std::getline(stream, item, separator)) result.push_back(item);
    return result;
}
static std::string join(const std::vector<std::string>& items) {
    std::string result;
    for (const auto& item : items) {
        if (!result.empty()) result += ',';
        result += item;
    }
    return result;
}
static void receipt(const Trace& t, const std::vector<std::string>& actual,
                    const std::string& profile) {
    if (actual != t.expected)
        throw std::runtime_error(t.id + " expected " + join(t.expected) + " actual " + join(actual));
    std::cout << "SHARED_SEALED_TRACE " << t.id << ' ' << profile
              << " PASS " << join(actual) << '\n';
}
static void gate_trace(const Trace& t) {
    Gate gate;
    std::array<Gate::Token, 2> tokens{};
    std::array<Gate::Mode, 2> modes{};
    std::vector<std::string> actual;
    for (const auto& op : t.ops) {
        CHECK(!op.empty() && (op.back() == '0' || op.back() == '1'));
        const auto owner = static_cast<std::size_t>(op.back() - '0');
        if (op == "release0" || op == "release1") {
            CHECK(tokens[owner] && gate.holds(tokens[owner], modes[owner]));
            CHECK(gate.release(tokens[owner]).empty());
            CHECK(!gate.holds(tokens[owner], modes[owner]));
            tokens[owner] = {};
            actual.push_back("ALLOW");
        } else {
            CHECK(op == "R0" || op == "R1" || op == "W0" || op == "W1");
            const auto mode = op.front() == 'W' ? Gate::Mode::Write : Gate::Mode::Read;
            const auto request = gate.request(mode);
            if (request.admission == Gate::Admission::queued) {
                // Corpus has nonblocking try semantics; native FIFO requests
                // queue. Cancel the actual queued request before reporting DENY.
                CHECK(!gate.holds(request.token, mode));
                CHECK(gate.waiting() == 1);
                CHECK(gate.release(request.token).empty());
                CHECK(!gate.holds(request.token, mode));
                actual.push_back("DENY");
            } else {
                CHECK(!tokens[owner]);
                tokens[owner] = request.token;
                modes[owner] = mode;
                CHECK(gate.holds(request.token, mode));
                actual.push_back("ALLOW");
            }
        }
        CHECK(gate.waiting() == 0);
        std::size_t readers = 0;
        bool writer = false;
        for (std::size_t i=0; i<tokens.size(); ++i) {
            if (!tokens[i]) continue;
            CHECK(gate.holds(tokens[i], modes[i]));
            if (modes[i] == Gate::Mode::Read) ++readers;
            else { CHECK(!writer); writer = true; }
        }
        CHECK(!writer || readers == 0);
        CHECK(gate.active_readers() == readers);
    }
    receipt(t, actual, "HOST_FIFO_TRY_CANCEL");
    for (const auto& token : tokens) if (token) CHECK(gate.release(token).empty());
    CHECK(gate.active_readers() == 0 && gate.retire().empty());
}
static void scalar_trace(const Trace& t) {
    constexpr std::uint64_t actor = 42;
    State state(actor, {
        {"count", {State::Type::Int, std::int64_t{0}}},
        {"seed", {State::Type::Int, std::int64_t{7}, false}},
        {"ready", {State::Type::Bool, true, false}}
    });
    CHECK(!t.ops.empty() && (t.ops.front() == "R0" || t.ops.front() == "W0"));
    const bool writable = t.ops.front() == "W0";
    const auto read = static_cast<std::uint32_t>(FunctionEffect::StateRead);
    const auto write = static_cast<std::uint32_t>(FunctionEffect::StateWrite);
    const FunctionEffects permitted{read | write};
    CriticalStateCallback meta{};
    meta.callback_critical = writable;
    meta.one_state_parameter = true;
    meta.inferred = {read | (writable ? write : 0u)};
    std::vector<std::string> actual;
    std::int64_t expected_count = 0;
    auto observed = state.critical(actor, 101, meta, permitted,
        [&](State::Access& access) -> State::Value {
            actual.push_back("ALLOW");
            CHECK(!state.ready_to_suspend(actor));
            for (std::size_t i = 1; i < t.ops.size(); ++i) {
                const auto& op = t.ops[i];
                bool accepted = true;
                if (op == "writeLetInt0" || op == "writeValInt0" || op == "writeValBool0") {
                    try {
                        if (op == "writeLetInt0") access.write("count", std::int64_t{1});
                        else if (op == "writeValInt0") access.write("seed", std::int64_t{8});
                        else access.write("ready", false);
                    } catch (const std::runtime_error&) { accepted = false; }
                    if (accepted && op == "writeLetInt0") expected_count = 1;
                } else if (op == "readValInt0") CHECK(std::get<std::int64_t>(access.read("seed")) == 7);
                else if (op == "readValBool0") CHECK(std::get<bool>(access.read("ready")));
                else throw std::runtime_error("unsupported scalar operation " + op);
                // Independently assert no forbidden writes changed values.
                CHECK(std::get<std::int64_t>(access.read("count")) == expected_count);
                CHECK(std::get<std::int64_t>(access.read("seed")) == 7);
                CHECK(std::get<bool>(access.read("ready")));
                actual.push_back(accepted ? "ALLOW" : "DENY");
            }
            return access.read("count");
        });
    CHECK(std::get<std::int64_t>(observed) == expected_count);
    CHECK(state.ready_to_suspend(actor));
    state.retire(actor);
    receipt(t, actual, "HOST_SCALAR");
}
int main(int argc, char** argv) {
    CHECK(argc == 2);
    std::ifstream input(argv[1]);
    CHECK(input.good());
    const std::set<std::string> expected_ids{
        "rw_readers", "writer_exclusion", "immutable_int_bool", "readonly_mutation",
        "stale_segment", "foreign_actor", "stop_revokes", "quiescence_waits_loan",
        "empty_stop_not_reclaim"};
    std::set<std::string> seen;
    std::string line;
    std::size_t executed = 0, unsupported = 0;
    while (std::getline(input, line)) {
        auto cols = split(line, '\t');
        CHECK(cols.size() == 3 && expected_ids.count(cols[0]) == 1);
        CHECK(seen.insert(cols[0]).second);
        Trace trace{cols[0], split(cols[1], ','), split(cols[2], ',')};
        CHECK(!trace.ops.empty() && trace.ops.size() == trace.expected.size());
        if (trace.id == "rw_readers" || trace.id == "writer_exclusion") {
            gate_trace(trace); ++executed;
        } else if (trace.id == "immutable_int_bool" || trace.id == "readonly_mutation") {
            scalar_trace(trace); ++executed;
        } else {
            // Do not use a dangling C++ Access or manufacture a second
            // scheduler identity. Scalar retirement is not two-phase STOP.
            std::cout << "SHARED_SEALED_TRACE " << trace.id
                      << " HOST UNSUPPORTED_PROFILE\n";
            ++unsupported;
        }
    }
    CHECK(seen == expected_ids && executed == 4 && unsupported == 5);
    std::cout << "SHARED_SEALED_TOTAL executed=4 unsupported=5\n";
}
