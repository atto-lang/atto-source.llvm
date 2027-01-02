// Answers requests to event-sourced actors, for event_sourced_calls_v1.test.mjs.
//   host DATABASE MOST_OPEN LIBRARY...   then requests in hex, one for each line.
// The answer is in hex too. "fail" makes the next commit end with an error, after it is stored.
#include <sqlite3.h>

#include <string>

static int failures = 0;
static int failing_exec(sqlite3* db, const char* sql, int (*row)(void*, int, char**, char**), void* data, char** error) {
    const int code = sqlite3_exec(db, sql, row, data, error);
    if (std::string(sql) != "COMMIT" || failures == 0) return code;
    --failures;
    return SQLITE_IOERR;
}
#define sqlite3_exec failing_exec
#include "EventSourcedCallsV1.hpp"
#undef sqlite3_exec

#include <dlfcn.h>

#include <iostream>

using namespace atto::event_sourced_v1;

int main(int count, char** args) {
    if (count < 4) return 64;
    std::vector<const Program*> programs;
    for (int i = 3; i < count; ++i) {
        void* library = dlopen(args[i], RTLD_NOW | RTLD_LOCAL);
        if (!library) return 65;
        programs.push_back(static_cast<const Program*>(dlsym(library, "atto_event_sourced_program_v1")));
    }
    Store store(args[1], "default");
    Calls calls(store, programs.data(), programs.size(), std::stoul(args[2]));
    for (std::string line; std::getline(std::cin, line);) {
        if (line == "fail") {
            failures = 3;
            continue;
        }
        std::string request;
        for (std::size_t i = 0; i + 1 < line.size(); i += 2) request += static_cast<char>(std::stoi(line.substr(i, 2), nullptr, 16));
        const std::string answer = calls.call(request);
        std::cout << hex(Bytes(answer.begin(), answer.end())) << std::endl;
    }
}
