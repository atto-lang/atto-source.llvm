// Answers requests to event-sourced actors, for event_sourced_calls_v1.test.mjs.
//   host DATABASE,... MOST_OPEN LIBRARY...   then requests in hex, one for each line.
// The answer is in hex too. "fail N SKIP" makes N commits end with an error, after they are stored, and SKIP good ones come first.
// "lose N" makes SQLite undo everything at the end of the Nth step of a shared commit. "together N" answers
// the next N requests in one call, and "commits" gives the number of commits until now.
// "busy N" makes the Nth promise or cancellation from now fail, and nothing of it is stored.
// "finish" ends open transfers, see Journals::finish_open(), and gives their number.
// "stop WHEN N" ends the program the Nth time that it gets to this step of a transaction.
// With C_HOST, the requests go through the actors of the C interface, one after the other. With
// C_CALLS, they go through its calls.
#include <sqlite3.h>

#include <string>

static int failures = 0, skipped = 0, losses = 0, commits = 0;
static int failing_exec(sqlite3* db, const char* sql, int (*row)(void*, int, char**, char**), void* data, char** error) {
    const bool commit = std::string(sql) == "COMMIT";
    if (commit) ++commits;
    if (losses && std::string(sql) == "RELEASE step" && --losses == 0) return sqlite3_exec(db, "ROLLBACK", row, data, error);
    const int code = sqlite3_exec(db, sql, row, data, error);
    if (!commit || failures == 0) return code;
    if (skipped) return --skipped, code;
    --failures;
    return SQLITE_IOERR;
}
#define sqlite3_exec failing_exec
#ifdef C_HOST
#include "event_sourced_calls_v1_c_host.hpp"
#elif defined(C_CALLS)
#include "event_sourced_calls_v1_c_calls.hpp"
#else
#include "EventSourcedCallsV1.hpp"
#endif
#undef sqlite3_exec

#include <dlfcn.h>
#include <unistd.h>

#include <iostream>
#include <sstream>

using namespace atto::event_sourced_v1;

#if !defined(C_HOST) && !defined(C_CALLS)
// As a group of computers that has no majority at the moment.
static int busy = 0;
struct Journal : Store {
    using Store::Store;
    static void ask() { if (busy && --busy == 0) fail("NO_MAJORITY"); }
    Settled prepare(const Part& part, const Bytes& home) override { return ask(), Store::prepare(part, home); }
    Receipt cancel(const Bytes& stream, std::int64_t epoch, const TransactionName& name, const Bytes& reply) override { return ask(), Store::cancel(stream, epoch, name, reply); }
};
#endif

int main(int count, char** args) {
    if (count < 4) return 64;
    std::vector<const Program*> programs;
    for (int i = 3; i < count; ++i) {
        void* library = dlopen(args[i], RTLD_NOW | RTLD_LOCAL);
        if (!library) return 65;
        programs.push_back(static_cast<const Program*>(dlsym(library, "atto_event_sourced_program_v1")));
    }
    std::vector<std::string> names;
    std::istringstream files(args[1]);
    for (std::string file; std::getline(files, file, ',');) names.push_back(file);
    std::string stop;
    int left = 0;
    const Probe probe = [&](const char* when, const std::string&) {
        if (stop == when && --left == 0) _exit(9);
    };
#ifdef C_HOST
    c_host::Calls calls(names, programs, probe);
#elif defined(C_CALLS)
    c_calls::Calls calls(names, programs, std::stoul(args[2]), probe);
#else
    std::vector<std::unique_ptr<Store>> stores;
    std::vector<Storage*> journals;
    for (const std::string& file : names) {
        stores.push_back(std::make_unique<Journal>(file, "default", true));
        journals.push_back(stores.back().get());
    }
    Calls calls(journals, programs.data(), programs.size(), std::stoul(args[2]), probe);
#endif
    std::vector<std::string> waiting;
    std::size_t together = 1;
    for (std::string line; std::getline(std::cin, line);) {
        if (line.rfind("fail ", 0) == 0) {
            std::istringstream(line.substr(5)) >> failures >> skipped;
            continue;
        }
        if (line.rfind("busy ", 0) == 0) {
            busy = std::stoi(line.substr(5));
            continue;
        }
        if (line.rfind("lose ", 0) == 0) {
            losses = std::stoi(line.substr(5));
            continue;
        }
        if (line.rfind("stop ", 0) == 0) {
            std::istringstream(line.substr(5)) >> stop >> left;
            continue;
        }
        if (line == "finish") {
            std::cout << calls.finish_open() << std::endl;
            continue;
        }
        if (line == "commits") {
            std::cout << commits << std::endl;
            continue;
        }
        if (line.rfind("together ", 0) == 0) {
            together = std::stoul(line.substr(9));
            continue;
        }
        std::string request;
        for (std::size_t i = 0; i + 1 < line.size(); i += 2) request += static_cast<char>(std::stoi(line.substr(i, 2), nullptr, 16));
        waiting.push_back(std::move(request));
        if (waiting.size() < together) continue;
#ifdef C_HOST
        std::vector<std::string> requests = std::move(waiting);
        for (std::string& one : requests) {
            const std::string answer = calls.call(one);
            std::cout << hex(Bytes(answer.begin(), answer.end())) << std::endl;
        }
#else
        const std::vector<std::string_view> requests(waiting.begin(), waiting.end());
        for (const std::string& answer : calls.call(requests)) std::cout << hex(Bytes(answer.begin(), answer.end())) << std::endl;
#endif
        waiting.clear();
        together = 1;
    }
}
