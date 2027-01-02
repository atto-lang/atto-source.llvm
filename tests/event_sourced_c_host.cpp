// The same host as event_sourced_actor_v1_host.cpp, but it only uses the C interface.
//   host DATABASE TENANT KEY   then the lines that are described there
#include "EventSourcedHostV1.h"

#include <cstdint>
#include <iostream>
#include <sstream>
#include <string>

extern "C" const char atto_event_sourced_program_v1[];
extern "C" void atto_event_sourced_test_fail(std::int32_t count, std::int32_t hide);
extern "C" void atto_event_sourced_test_hold(const char* when);
using Input = atto_event_sourced_bytes_v1;
using Actor = atto_event_sourced_actor_v1;

static Input view(const std::string& of) { return {reinterpret_cast<const std::uint8_t*>(of.data()), static_cast<std::int64_t>(of.size())}; }
static std::string text(Input in) { return {reinterpret_cast<const char*>(in.data), static_cast<std::size_t>(in.length)}; }
static std::string hex(Input in) {
    std::string out;
    for (std::int64_t i = 0; i < in.length; ++i) (out += "0123456789abcdef"[in.data[i] >> 4]) += "0123456789abcdef"[in.data[i] & 15];
    return out;
}
static std::string unhex(const std::string& in) {
    std::string out;
    if (in != "-") for (std::size_t i = 0; i + 1 < in.size(); i += 2) out += static_cast<char>(std::stoi(in.substr(i, 2), nullptr, 16));
    return out;
}
static std::string effects(Actor* actor) {
    std::string out;
    for (atto_event_sourced_effect_v1 effect; atto_event_sourced_take_effect_v1(actor, &effect);)
        out += " " + text(effect.id) + ":" + text(effect.operation) + ":" + std::to_string(effect.position) + ":" + hex(effect.type) + ":" + hex(effect.value);
    return out;
}
static atto_event_sourced_reply_v1_t finish(Actor* actor, std::int32_t more) {
    for (; more; more = atto_event_sourced_next_v1(actor)) atto_event_sourced_work_v1(actor);
    atto_event_sourced_reply_v1_t reply;
    atto_event_sourced_reply_v1(actor, &reply);
    return reply;
}

int main(int count, char** args) {
    if (count != 4) return 64;
    static constexpr const char* NAMES[] = {"COMMITTED", "REFUSED", "CONFLICT", "FAULT", "STALE", "OUTCOME_UNKNOWN", "UNAVAILABLE"};
    char error[64];
    const std::string file = args[1], tenant = args[2], key = args[3];
    auto* store = atto_event_sourced_store_open_v1(view(file), view(tenant), error);
    if (!store) return std::cout << "failed " << error << std::endl, 1;
    auto* actor = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(key), error);
    if (!actor) return std::cout << "failed " << error << std::endl, atto_event_sourced_store_close_v1(store), 1;
    const auto opened = finish(actor, atto_event_sourced_open_v1(actor));
    if (opened.status != 0) std::cout << "failed " << text(opened.detail) << std::endl;
    else {
        atto_event_sourced_state_v1 now;
        atto_event_sourced_state_of_v1(actor, &now);
        std::cout << "ready " << now.version << ' ' << hex(now.state) << ' ' << now.replayed << ' ' << now.epoch << effects(actor) << std::endl;
        for (std::string line; std::getline(std::cin, line);) {
            std::istringstream in(line);
            std::string word, operation, command;
            in >> word >> operation >> command;
            if (word == "save") {
                finish(actor, atto_event_sourced_save_v1(actor));
                std::cout << "saved" << std::endl;
                continue;
            }
            if (word == "lose" || word == "hide") {
                atto_event_sourced_test_fail(std::stoi(operation), word == "hide");
                std::cout << "armed" << std::endl;
                continue;
            }
            atto_event_sourced_test_hold(word == "hold-before" ? "before-append" : word == "hold-after" ? "after-commit" : "");
            const std::string encoded = word == "confirm" ? "" : unhex(command);
            const auto reply = finish(actor, word == "confirm" ? atto_event_sourced_confirm_v1(actor, view(operation), std::stoll(command))
                                                               : atto_event_sourced_submit_v1(actor, view(operation), view(encoded)));
            std::cout << NAMES[reply.status] << ' ' << reply.version << ' ' << (reply.duplicate ? "duplicate" : "new") << ' '
                      << (reply.state.data ? hex(reply.state) : "-") << ' ' << (reply.detail.length ? hex(reply.detail) : "-") << effects(actor) << std::endl;
        }
    }
    atto_event_sourced_actor_free_v1(actor);
    atto_event_sourced_store_close_v1(store);
    return opened.status != 0;
}
