// Runs several compiled event-sourced actors for event_sourced_transaction_v1.test.mjs.
//   host DATABASE TENANT (LIBRARY KEY)...   then lines:
//     commit OPERATION ACTOR:COMMAND...       actors are numbers, counted from 0
//     submit OPERATION ACTOR:COMMAND          the actor alone
//     elsewhere OPERATION ACTOR:COMMAND...    the first actor is opened from a second store
//     hold before-append|after-commit         the next commit stops there, until a kill
//     lose COUNT | hide COUNT                 the next COUNT commits report a failure.
//                                             "lose" stores nothing, "hide" stores all
//     save ACTOR
//   host together FOLDER   opens 40 new files, each from four programs at once, and prints
//                          how many of the programs could not open theirs
// Commands are hex, and "-" is an empty one. Each answer is one line of JSON.
// With C_HOST, all of this goes through the C interface.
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
#ifdef C_HOST
#include "event_sourced_transaction_v1_c_host.hpp"
#else
#include "EventSourcedTransactionV1.hpp"
#endif
#undef sqlite3_exec

#include <dlfcn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <iostream>
#include <memory>
#include <sstream>

using namespace atto::event_sourced_v1;
#ifdef C_HOST
// A using declaration would be ambiguous here.
#define Actor c_host::Actor
#define Store c_host::Store
#define Transaction c_host::Transaction
#endif

static const char* name(Status status) {
    static constexpr const char* NAMES[] = {"COMMITTED", "REFUSED", "CONFLICT", "FAULT", "STALE", "OUTCOME_UNKNOWN", "UNAVAILABLE"};
    return NAMES[static_cast<int>(status)];
}
static Bytes unhex(const std::string& text) {
    Bytes out;
    if (text == "-") return out;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) out.push_back(static_cast<std::uint8_t>(std::stoi(text.substr(i, 2), nullptr, 16)));
    return out;
}
/// Details have only plain letters here.
static std::string json(const Reply& reply) {
    return std::string("{\"status\":\"") + name(reply.status) + "\",\"version\":" + std::to_string(reply.version) + ",\"duplicate\":" +
           (reply.duplicate ? "true" : "false") + ",\"detail\":\"" + reply.detail + "\"}";
}
static std::string json(Actor& actor) {
    std::string out = "{\"version\":" + std::to_string(actor.machine().version()) + ",\"state\":\"" + hex(actor.machine().state()) + "\",\"effects\":[";
    const auto effects = actor.take_effects();
    for (std::size_t i = 0; i < effects.size(); ++i)
        out += std::string(i ? "," : "") + "\"" + effects[i].operation + ":" + std::to_string(effects[i].position) + ":" + hex(effects[i].value) + "\"";
    return out + "]}";
}

static int open_together(const std::string& folder) {
    int failed = 0;
    for (int file = 0; file < 40; ++file) {
        int gate[2];
        if (pipe(gate) != 0) return 70;
        pid_t programs[4];
        for (pid_t& program : programs) {
            program = fork();
            if (program < 0) return 71;
            if (program != 0) continue;
            (void)close(gate[1]);
            char none;
            const bool opened = read(gate[0], &none, 1) == 0; // All start when the gate closes.
            try {
                const Store store(folder + "/together-" + std::to_string(file) + ".db", "tenant-a");
                _exit(opened ? 0 : 1);
            } catch (const Error&) {
                _exit(1);
            }
        }
        (void)close(gate[0]);
        (void)close(gate[1]);
        for (const pid_t program : programs) {
            int status = 0;
            failed += waitpid(program, &status, 0) != program || status != 0;
        }
    }
    std::cout << failed << std::endl;
    return 0;
}

int main(int count, char** args) {
    if (count == 3 && std::string(args[1]) == "together") return open_together(args[2]);
    if (count < 5 || count % 2 != 1) return 64;
    std::string hold, line;
    const Probe probe = [&](const char* when, const std::string&) {
        if (hold != when) return;
        std::cout << "\"holding\"" << std::endl;
        for (;;) pause();
    };
    try {
        Store store(args[1], args[2]);
        std::vector<const Program*> programs;
        std::vector<std::unique_ptr<Actor>> actors;
        for (int i = 3; i < count; i += 2) {
            void* library = dlopen(args[i], RTLD_NOW | RTLD_LOCAL);
            if (!library) return std::cerr << dlerror() << std::endl, 65;
            programs.push_back(static_cast<const Program*>(dlsym(library, "atto_event_sourced_program_v1")));
            actors.push_back(std::make_unique<Actor>(store, *programs.back(), args[i + 1], probe));
        }
        const auto all = [&] {
            std::string out = "\"actors\":[";
            for (std::size_t i = 0; i < actors.size(); ++i) out += (i ? "," : "") + json(*actors[i]);
            return out + "]";
        };
        std::cout << "{" << all() << "}" << std::endl;
        while (std::getline(std::cin, line)) {
            std::istringstream in(line);
            std::string word, operation, one;
            in >> word >> operation;
            if (word == "hold") hold = operation;
            else if (word == "save") actors.at(std::stoul(operation))->save();
            else if (word == "lose" || word == "hide") {
                failures = std::stoi(operation);
                hidden = word == "hide";
            } else {
                std::vector<Transaction::Command> commands;
                while (in >> one) commands.push_back({actors.at(std::stoul(one)).get(), unhex(one.substr(one.find(':') + 1))});
                std::unique_ptr<Store> second;
                std::unique_ptr<Actor> other;
                if (word == "elsewhere") {
                    second = std::make_unique<Store>(args[1], args[2]);
                    other = std::make_unique<Actor>(*second, *programs[0], "elsewhere");
                    commands.at(0).actor = other.get();
                }
                std::string answer;
                if (word == "submit") answer = json(commands.at(0).actor->submit(operation, std::move(commands[0].command)));
                else {
                    const TransactionReply reply = Transaction::commit(operation, std::move(commands));
                    answer = std::string("{\"status\":\"") + name(reply.status) + "\",\"part\":" + (reply.part ? std::to_string(*reply.part) : "null") +
                             ",\"detail\":\"" + reply.detail + "\",\"replies\":[";
                    for (std::size_t i = 0; i < reply.replies.size(); ++i) answer += (i ? "," : "") + json(reply.replies[i]);
                    answer += "]}";
                }
                std::cout << answer.substr(0, answer.size() - 1) << "," << all() << "}" << std::endl;
                continue;
            }
            std::cout << "\"done\"" << std::endl;
        }
    } catch (const Error& error) {
        std::cout << "{\"failed\":\"" << error.what() << "\"}" << std::endl;
        return 1;
    }
}
