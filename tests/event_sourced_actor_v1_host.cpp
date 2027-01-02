// Runs one compiled event-sourced actor for event_sourced_actor_v1.test.mjs.
//   host DATABASE TENANT KEY   then lines: [hold-before|hold-after|submit] OPERATION COMMAND
//                                          confirm OPERATION POSITION | save
//                                          lose COUNT | hide COUNT
// The next COUNT commits report a failure. "lose" stores nothing, and "hide" stores all.
//   host --types               then lines: value TYPE BYTES | extends TYPE OLDER | sha256 BYTES
// Values, types and bytes are hex. "-" is an empty value. Each answer ends with the
// effects to send, as ID:OPERATION:POSITION:TYPE:VALUE.
#include <sqlite3.h>

#include <string>

static int failures = 0;
static bool hidden = false;
static int failing_exec(sqlite3* db, const char* sql, int (*row)(void*, int, char**, char**), void* data, char** error) {
    if (std::string(sql) != "COMMIT" || failures == 0) return sqlite3_exec(db, sql, row, data, error);
    --failures;
    if (hidden) (void)sqlite3_exec(db, sql, row, data, error);
    return SQLITE_IOERR;
}
#define sqlite3_exec failing_exec
#include "EventSourcedActorV1.hpp"
#undef sqlite3_exec

#include <unistd.h>

#include <iostream>
#include <sstream>

using namespace atto::event_sourced_v1;
extern "C" const Program atto_event_sourced_program_v1;

static Bytes unhex(const std::string& text) {
    Bytes out;
    if (text == "-") return out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) out.push_back(static_cast<std::uint8_t>(std::stoi(text.substr(i, 2), nullptr, 16)));
    return out;
}
static std::string unhex_text(const std::string& text) {
    const Bytes bytes = unhex(text);
    return {bytes.begin(), bytes.end()};
}

static std::string types(const std::string& line) {
    std::istringstream in(line);
    std::string word, type, other;
    in >> word >> type >> other;
    try {
        if (word == "sha256") return hex(sha256(unhex(type)));
        const Type parsed(unhex_text(type));
        if (word == "extends") return parsed.extends(Type(unhex_text(other))) ? "true" : "false";
        const Value value = parsed.decode(unhex(other));
        return hex(parsed.encode(value.cells.data())) + " " + hex(parsed.identity(value.cells.data()));
    } catch (const Error& error) { return error.what(); }
}

static std::string effects(Actor& actor) {
    std::string out;
    for (const Effect& effect : actor.take_effects())
        out += " " + effect.id + ":" + effect.operation + ":" + std::to_string(effect.position) + ":" + hex(effect.type) + ":" + hex(effect.value);
    return out;
}

int main(int count, char** args) {
    std::string line;
    if (count == 2) {
        while (std::getline(std::cin, line)) std::cout << types(line) << std::endl;
        return 0;
    }
    if (count != 4) return 64;
    static constexpr const char* NAMES[] = {"COMMITTED", "REFUSED", "CONFLICT", "FAULT", "STALE", "OUTCOME_UNKNOWN", "UNAVAILABLE"};
    try {
        std::string hold;
        Store store(args[1], args[2]);
        Actor actor(store, atto_event_sourced_program_v1, args[3], [&](const char* when, const std::string&) {
            if (hold != when) return;
            std::cout << "holding" << std::endl;
            for (;;) pause();
        });
        const Machine& now = actor.machine();
        std::cout << "ready " << now.version() << ' ' << hex(now.state()) << ' ' << now.replayed() << ' ' << now.epoch() << effects(actor) << std::endl;
        while (std::getline(std::cin, line)) {
            std::istringstream in(line);
            std::string word, operation, command;
            in >> word >> operation >> command;
            if (word == "save") {
                actor.save();
                std::cout << "saved" << std::endl;
                continue;
            }
            if (word == "lose" || word == "hide") {
                failures = std::stoi(operation);
                hidden = word == "hide";
                std::cout << "armed" << std::endl;
                continue;
            }
            hold = word == "hold-before" ? "before-append" : word == "hold-after" ? "after-commit" : "";
            Effect effect;
            effect.operation = operation;
            if (word == "confirm") effect.position = std::stoll(command);
            const Reply reply = word == "confirm" ? actor.confirm(effect) : actor.submit(operation, unhex(command));
            std::cout << NAMES[static_cast<int>(reply.status)] << ' ' << reply.version << ' ' << (reply.duplicate ? "duplicate" : "new") << ' '
                      << (reply.state ? hex(*reply.state) : "-") << ' ' << (reply.detail.empty() ? "-" : hex(reply.detail)) << effects(actor) << std::endl;
        }
    } catch (const Error& error) {
        std::cout << "failed " << error.what() << std::endl;
        return 1;
    }
}
