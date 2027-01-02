// Calls of the C interface in an unusual order, and from several threads.
//   order DATABASE          the library was built without a journal on several computers
//   order DATABASE nodes    it was built with event_sourced_nodes_fixture.hpp, and opens that
#include "EventSourcedHostV1.h"

#include <signal.h>
#include <sqlite3.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

extern "C" const char atto_event_sourced_program_v1[];
extern "C" void atto_event_sourced_test_fail(std::int32_t count, std::int32_t hide);
extern "C" void atto_event_sourced_test_hold(const char* when);
using Input = atto_event_sourced_bytes_v1;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

static Input view(const std::string& of) { return {reinterpret_cast<const std::uint8_t*>(of.data()), static_cast<std::int64_t>(of.size())}; }
static std::string said(atto_event_sourced_actor_v1* actor) {
    atto_event_sourced_reply_v1_t reply;
    atto_event_sourced_reply_v1(actor, &reply);
    return std::to_string(reply.status) + " " + std::to_string(reply.version) + " " + std::string(reinterpret_cast<const char*>(reply.detail.data), static_cast<std::size_t>(reply.detail.length));
}
static std::string finish(atto_event_sourced_actor_v1* actor, std::int32_t more) {
    for (; more; more = atto_event_sourced_next_v1(actor)) atto_event_sourced_work_v1(actor);
    return said(actor);
}

using Transaction = atto_event_sourced_transaction_v1;
/// Status, whether it is stored, the part and the detail.
static std::string said(Transaction* all) {
    atto_event_sourced_transaction_reply_v1_t reply;
    atto_event_sourced_transaction_reply_v1(all, &reply);
    return std::to_string(reply.status) + " " + std::to_string(reply.stored) + " " + std::to_string(reply.part) + " " +
           std::string(reinterpret_cast<const char*>(reply.detail.data), static_cast<std::size_t>(reply.detail.length));
}
static std::int32_t start(Transaction* all, const std::string& operation, const std::string& one, const std::string& two) {
    const Input commands[] = {view(one), view(two)};
    return atto_event_sourced_transaction_commit_v1(all, view(operation), commands);
}
static std::string commit(Transaction* all, const std::string& operation, const std::string& one, const std::string& two) {
    for (auto more = start(all, operation, one, two); more; more = atto_event_sourced_transaction_next_v1(all)) atto_event_sourced_transaction_work_v1(all);
    return said(all);
}

/// Two actors, and a transaction that the host uses wrongly.
static void transactions(atto_event_sourced_store_v1* store) {
    const std::string deposit("\0\0\0\2\0\0\0\0\0\0\0\7", 12), withdraw("\0\0\0\3\0\0\0\0\0\0\0\1", 12);
    char error[64];
    atto_event_sourced_actor_v1* two[2];
    const auto owners = [&](bool open) {
        for (int i = 0; i < 2; ++i) {
            two[i] = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(i ? "right" : "left"), error);
            if (open) CHECK(finish(two[i], atto_event_sourced_open_v1(two[i])).rfind("0 ", 0) == 0);
        }
        return atto_event_sourced_transaction_new_v1(two, 2);
    };
    const auto forget = [&](Transaction* all) {
        if (all) atto_event_sourced_transaction_free_v1(all);
        for (auto* actor : two) atto_event_sourced_actor_free_v1(actor);
    };

    auto* all = owners(false);
    CHECK(said(all) == "6 0 -1 NOT_STARTED");
    CHECK(atto_event_sourced_transaction_next_v1(all) == 0);
    atto_event_sourced_transaction_work_v1(all);
    CHECK(commit(all, "t", deposit, deposit) == "6 0 0 NOT_OPEN");
    CHECK(finish(two[0], atto_event_sourced_open_v1(two[0])) == "0 0 ");
    CHECK(commit(all, "t", deposit, deposit) == "6 0 1 NOT_OPEN");
    CHECK(finish(two[1], atto_event_sourced_open_v1(two[1])) == "0 0 ");
    CHECK(commit(all, "bad\n", deposit, deposit).rfind("3 0 0 INVALID_COMMAND", 0) == 0);

    // Without the work there is no result, and doing it twice changes nothing.
    CHECK(start(all, "t", deposit, deposit) == 1);
    CHECK(atto_event_sourced_transaction_next_v1(all) == 1);
    atto_event_sourced_transaction_work_v1(all);
    atto_event_sourced_transaction_work_v1(all);
    CHECK(atto_event_sourced_transaction_next_v1(all) == 0);
    CHECK(atto_event_sourced_transaction_next_v1(all) == 0);
    CHECK(said(all) == "0 1 -1 " && said(two[0]) == "0 2 " && said(two[1]) == "0 2 ");
    // The same object can commit again, and the actors can work alone between.
    CHECK(finish(two[0], atto_event_sourced_submit_v1(two[0], view("alone"), view(deposit))) == "0 3 ");
    CHECK(commit(all, "u", withdraw, deposit) == "0 1 -1 ");
    CHECK(commit(all, "u", withdraw, withdraw) == "2 0 0 OPERATION_CONFLICT");

    // An actor that is used before the reply stops both, and nobody knows what is stored.
    for (const bool worked : {false, true}) {
        const std::string name = worked ? "broken-after" : "broken-before";
        CHECK(start(all, name, deposit, deposit) == 1);
        if (worked) atto_event_sourced_transaction_work_v1(all);
        CHECK(finish(two[1], atto_event_sourced_submit_v1(two[1], view("x"), view(deposit))) == "6 0 NOT_FINISHED");
        CHECK(said(all) == "5 0 -1 NOT_FINISHED" && atto_event_sourced_transaction_next_v1(all) == 0);
        CHECK(finish(two[0], atto_event_sourced_submit_v1(two[0], view("x"), view(deposit))) == "6 0 NOT_FINISHED");
        CHECK(commit(all, name, deposit, deposit) == "6 0 0 NOT_FINISHED");
        forget(all);
        all = owners(true);
        CHECK(commit(all, name, deposit, deposit) == "0 1 -1 ");
        atto_event_sourced_reply_v1_t reply;
        atto_event_sourced_reply_v1(two[1], &reply);
        CHECK((reply.duplicate != 0) == worked);
    }
    // So does freeing the transaction, or starting it again, or freeing one of the actors.
    CHECK(start(all, "freed", deposit, deposit) == 1);
    atto_event_sourced_transaction_free_v1(all);
    CHECK(finish(two[0], atto_event_sourced_save_v1(two[0])) == "0 6 ");
    CHECK(finish(two[0], atto_event_sourced_submit_v1(two[0], view("x"), view(deposit))) == "6 0 NOT_FINISHED");
    forget(nullptr);
    all = owners(true);
    CHECK(start(all, "again", deposit, deposit) == 1);
    CHECK(commit(all, "again", deposit, deposit) == "6 0 0 NOT_FINISHED");
    forget(all);
    all = owners(true);
    CHECK(start(all, "gone", deposit, deposit) == 1);
    atto_event_sourced_actor_free_v1(two[1]);
    CHECK(said(all) == "5 0 -1 NOT_FINISHED");
    CHECK(finish(two[0], atto_event_sourced_submit_v1(two[0], view("x"), view(deposit))) == "6 0 NOT_FINISHED");
    atto_event_sourced_transaction_free_v1(all);
    atto_event_sourced_actor_free_v1(two[0]);

    // An actor that is released before the reply can still be released.
    all = owners(true);
    CHECK(start(all, "released", deposit, deposit) == 1);
    CHECK(finish(two[0], atto_event_sourced_release_v1(two[0])) == "0 0 ");
    CHECK(said(all) == "5 0 -1 NOT_FINISHED");
    CHECK(commit(all, "released", deposit, deposit) == "6 0 0 CLOSED");
    forget(all);
    all = atto_event_sourced_transaction_new_v1(nullptr, 0);
    CHECK(atto_event_sourced_transaction_commit_v1(all, view("none"), nullptr) == 0 && said(all) == "3 0 -1 INVALID_TRANSACTION");
    atto_event_sourced_transaction_free_v1(all);
}

/// Opens an actor once, and then looks whether it is in this file of the store.
static bool in_file(const std::string& file, atto_event_sourced_store_v1* store, const std::string& key) {
    char error[64];
    auto* actor = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(key), error);
    CHECK(finish(actor, atto_event_sourced_open_v1(actor)).rfind("0 ", 0) == 0);
    atto_event_sourced_actor_free_v1(actor);
    sqlite3* db = nullptr;
    sqlite3_stmt* found = nullptr;
    CHECK(sqlite3_open(file.c_str(), &db) == SQLITE_OK);
    CHECK(sqlite3_prepare_v2(db, "SELECT 1 FROM streams WHERE instr(id, CAST(? AS BLOB))", -1, &found, nullptr) == SQLITE_OK);
    CHECK(sqlite3_bind_text(found, 1, key.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    const bool here = sqlite3_step(found) == SQLITE_ROW;
    sqlite3_finalize(found);
    sqlite3_close(db);
    return here;
}

/// A program has stopped in the middle of a transaction, and another actor of it is opened here.
/// The home is half open, and must not lose its owner. Or it is open, but nobody knows what
/// storage did for it last. Then somebody else has to take it, before it can cancel.
static void left_open(const std::string& file, bool half) {
    const std::string deposit("\0\0\0\2\0\0\0\0\0\0\0\7", 12), tenant = "tenant-a", files[] = {file + (half ? ".6" : ".4"), file + (half ? ".7" : ".5")};
    char error[512];
    const auto open = [&] {
        const Input paths[] = {view(files[0]), view(files[1])};
        auto* store = atto_event_sourced_store_open_several_v1(paths, 2, view(tenant), error);
        CHECK(store);
        return store;
    };
    const auto actor = [&](atto_event_sourced_store_v1* store, const std::string& key) {
        auto* out = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(key), error);
        CHECK(finish(out, atto_event_sourced_open_v1(out)).rfind("0 ", 0) == 0);
        return out;
    };
    const auto epoch = [](const atto_event_sourced_actor_v1* of) {
        atto_event_sourced_state_v1 now;
        atto_event_sourced_state_of_v1(of, &now);
        return now.epoch;
    };
    // The actor in the first file is the home.
    std::string keys[2];
    auto* store = open();
    for (int i = 0; keys[0].empty() || keys[1].empty(); ++i) {
        const std::string key = "key-" + std::to_string(i);
        keys[in_file(files[0], store, key) ? 0 : 1] = key;
    }
    atto_event_sourced_store_close_v1(store);

    int pipes[2];
    CHECK(pipe(pipes) == 0);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        CHECK(dup2(pipes[1], 1) == 1);  // The library says there when it has stopped.
        auto* mine = open();
        atto_event_sourced_actor_v1* two[] = {actor(mine, keys[0]), actor(mine, keys[1])};
        atto_event_sourced_test_hold("after-prepare");
        commit(atto_event_sourced_transaction_new_v1(two, 2), "open", deposit, deposit);
        _exit(1);
    }
    char one;
    CHECK(read(pipes[0], &one, 1) == 1 && one == 'h');
    CHECK(kill(child, SIGKILL) == 0 && waitpid(child, nullptr, 0) == child);
    close(pipes[0]);
    close(pipes[1]);

    store = open();
    atto_event_sourced_actor_v1 *home = nullptr, *other = nullptr;
    if (half) {
        home = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(keys[0]), error);
        CHECK(atto_event_sourced_open_v1(home) == 1);
        atto_event_sourced_work_v1(home);  // It is the owner now, and has read nothing.
        other = actor(store, keys[1]);
        CHECK(finish(home, atto_event_sourced_next_v1(home)).rfind("0 ", 0) == 0);
    } else {
        home = actor(store, keys[0]);
        const std::int64_t first = epoch(home);
        atto_event_sourced_test_fail(1000, 0);
        CHECK(atto_event_sourced_submit_v1(home, view("lost"), view(deposit)) == 1);
        atto_event_sourced_work_v1(home);
        atto_event_sourced_test_fail(0, 0);
        other = actor(store, keys[1]);  // The home has not heard of its outcome yet.
        CHECK(atto_event_sourced_next_v1(home) == 0 && said(home).rfind("5 ", 0) == 0);
        atto_event_sourced_actor_free_v1(home);
        home = actor(store, keys[0]);
        CHECK(epoch(home) == first + 2);
        CHECK(finish(home, atto_event_sourced_submit_v1(home, view("lost"), view(deposit))) == "0 2 ");
    }
    atto_event_sourced_actor_v1* two[] = {home, other};
    auto* all = atto_event_sourced_transaction_new_v1(two, 2);
    CHECK(commit(all, "open", deposit, deposit) == "0 1 -1 " && said(home) == (half ? "0 2 " : "0 3 ") && said(other) == "0 2 ");
    atto_event_sourced_transaction_free_v1(all);
    atto_event_sourced_actor_free_v1(home);
    atto_event_sourced_actor_free_v1(other);
    atto_event_sourced_store_close_v1(store);
}

/// Several programs open the same files at the same moment.
static void open_together(const std::string& file) {
    std::vector<pid_t> programs;
    int pipes[2];
    CHECK(pipe(pipes) == 0);
    for (int i = 0; i < 4; ++i) {
        programs.push_back(fork());
        CHECK(programs.back() >= 0);
        if (programs.back() != 0) continue;
        close(pipes[1]);
        char none;
        CHECK(read(pipes[0], &none, 1) == 0);  // All of them go on when this is closed.
        for (int round = 0; round < 25; ++round) {
            const std::string one = file + ".8-" + std::to_string(round), two = file + ".9-" + std::to_string(round), tenant = "tenant-a";
            const Input paths[] = {view(one), view(two)};
            char error[512];
            auto* store = atto_event_sourced_store_open_several_v1(paths, 2, view(tenant), error);
            if (!store) std::fprintf(stderr, "round %d: %s\n", round, error);
            CHECK(store);
            atto_event_sourced_store_close_v1(store);
        }
        _exit(0);
    }
    close(pipes[0]);
    close(pipes[1]);
    for (const pid_t program : programs) {
        int status;
        CHECK(waitpid(program, &status, 0) == program && status == 0);
    }
}

/// Two files that are one store, and its users on several threads.
static void several(const std::string& file) {
    const std::string deposit("\0\0\0\2\0\0\0\0\0\0\0\7", 12), tenant = "tenant-a", one = file + ".1", two = file + ".2";
    char error[512];
    const auto open = [&](const std::vector<std::string>& files) {
        std::vector<Input> paths;
        for (const std::string& path : files) paths.push_back(view(path));
        return atto_event_sourced_store_open_several_v1(paths.data(), static_cast<std::int64_t>(paths.size()), view(tenant), error);
    };
    CHECK(!open({}) && error == std::string("INVALID_JOURNALS"));
    CHECK(!open({one}) && error == std::string("INVALID_JOURNALS"));
    CHECK(!open({one, one}) && error == std::string("SAME_JOURNAL_TWICE"));
    const Input groups[] = {view(one), view(two)};
    CHECK(!atto_event_sourced_store_open_several_nodes_v1(groups, 2, error) && error == std::string("NOT_BUILT_IN"));
    // It was used alone, and has actors.
    CHECK(!open({file, one}) && std::string(error).rfind("JOURNAL_ORDER", 0) == 0);
    auto* store = open({two, file + ".3"});
    CHECK(store);
    atto_event_sourced_store_close_v1(store);
    CHECK(!open({file + ".3", two}) && std::string(error).rfind("JOURNAL_ORDER", 0) == 0);
    CHECK(!atto_event_sourced_store_open_v1(view(two), view(tenant), error) && error == std::string("ONE_OF_SEVERAL_JOURNALS"));
    store = open({two, file + ".3"});
    CHECK(store && atto_event_sourced_store_finish_open_v1(store) == 0);

    // While one file does not answer, actors in the other one can be opened.
    {
        char why[64];
        std::string here, there;
        for (int i = 0; here.empty() || there.empty(); ++i) {
            const std::string key = "place-" + std::to_string(i);
            (in_file(two, store, key) ? here : there) = key;
        }
        auto* waits = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(there), why);
        CHECK(finish(waits, atto_event_sourced_open_v1(waits)).rfind("0 ", 0) == 0);
        sqlite3* db = nullptr;
        CHECK(sqlite3_open((file + ".3").c_str(), &db) == SQLITE_OK);
        CHECK(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK);
        std::atomic<bool> started{false}, ended{false};
        std::thread slow([&] {
            CHECK(atto_event_sourced_submit_v1(waits, view("slow"), view(deposit)) == 1);
            started = true;
            atto_event_sourced_work_v1(waits);
            ended = true;
        });
        while (!started) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        auto* quick = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(here), why);
        CHECK(finish(quick, atto_event_sourced_open_v1(quick)).rfind("0 ", 0) == 0);
        CHECK(!ended);
        CHECK(sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK);
        slow.join();
        sqlite3_close(db);
        CHECK(atto_event_sourced_next_v1(waits) == 0 && said(waits).rfind("0 ", 0) == 0);
        atto_event_sourced_actor_free_v1(waits);
        atto_event_sourced_actor_free_v1(quick);
    }

    // Each has eight actors, and some are in each file.
    const auto user = [&](const std::string& name) {
        char why[64];
        std::vector<atto_event_sourced_actor_v1*> actors;
        const auto start = [&] {
            actors.clear();
            for (int i = 0; i < 8; ++i) {
                actors.push_back(atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(name + std::to_string(i)), why));
                CHECK(finish(actors.back(), atto_event_sourced_open_v1(actors.back())).rfind("0 ", 0) == 0);
            }
            return atto_event_sourced_transaction_new_v1(actors.data(), 8);
        };
        const std::vector<Input> commands(8, view(deposit));
        auto* all = start();
        const auto begin = [&](const std::string& operation) { return atto_event_sourced_transaction_commit_v1(all, view(operation), commands.data()); };
        const auto commit = [&](const std::string& operation) {
            for (auto more = begin(operation); more; more = atto_event_sourced_transaction_next_v1(all)) atto_event_sourced_transaction_work_v1(all);
            return said(all);
        };
        for (int i = 1; i <= 20; ++i) {
            CHECK(commit("t" + std::to_string(i)) == "0 1 -1 ");
            CHECK(said(actors[i % 8]) == "0 " + std::to_string(i + 1) + " ");  // The first one stores two events.
            for (auto* actor : actors) CHECK(atto_event_sourced_stopped_v1(actor) == 0);
        }
        CHECK(commit("t1") == "0 1 -1 " && said(actors[0]) == "0 0 ");  // The second time.
        // Without the work there is no result, and doing it twice changes nothing.
        CHECK(begin("u") == 1 && atto_event_sourced_transaction_next_v1(all) == 1);
        atto_event_sourced_transaction_work_v1(all);
        atto_event_sourced_transaction_work_v1(all);
        CHECK(atto_event_sourced_transaction_next_v1(all) == 0 && said(actors[0]) == "0 22 ");
        // An actor that is used before the reply stops all of them.
        CHECK(begin("v") == 1);
        atto_event_sourced_transaction_work_v1(all);
        CHECK(finish(actors[3], atto_event_sourced_submit_v1(actors[3], view("x"), view(deposit))) == "6 0 NOT_FINISHED");
        CHECK(said(all) == "5 0 -1 NOT_FINISHED" && atto_event_sourced_stopped_v1(actors[0]) == 1);
        atto_event_sourced_transaction_free_v1(all);
        for (auto* actor : actors) atto_event_sourced_actor_free_v1(actor);
        all = start();
        CHECK(commit("v") == "0 1 -1 ");
        CHECK(finish(actors[0], atto_event_sourced_submit_v1(actors[0], view("w"), view(deposit))) == "0 24 ");
        atto_event_sourced_transaction_free_v1(all);
        for (auto* actor : actors) {
            CHECK(finish(actor, atto_event_sourced_release_v1(actor)) == "0 0 ");
            CHECK(atto_event_sourced_stopped_v1(actor) == 1);
            atto_event_sourced_actor_free_v1(actor);
        }
    };
    std::vector<std::thread> threads;
    for (const char* name : {"a", "b", "c"}) threads.emplace_back(user, name);
    for (int i = 0; i < 20; ++i) {
        // It never ends a transaction of somebody who is still there.
        CHECK(atto_event_sourced_store_finish_open_v1(store) == 0);
        atto_event_sourced_store_renew_v1(store);
    }
    for (std::thread& thread : threads) thread.join();
    atto_event_sourced_store_close_v1(store);
}

int main(int count, char** args) {
    char error[64], why[512];
    const bool nodes = count > 2;
    const std::string file = args[1], tenant = "tenant-a", key = "account-42", bad = "a\nb", nothing;
    const std::string deposit("\0\0\0\2\0\0\0\0\0\0\0\7", 12);
    CHECK(!atto_event_sourced_store_open_v1(view("relative.db"), view(tenant), error) && error == std::string("INVALID_PATH"));
    CHECK(!atto_event_sourced_store_open_v1(view(file), view(bad), error) && error == std::string("INVALID_NAME"));
    CHECK(!atto_event_sourced_store_open_nodes_v1(view("no-such"), why));
    // All of a long reason is there.
    if (nodes) CHECK(std::string(why).rfind("JOURNAL_CONFIGURATION: no-such", 0) == 0 && std::string(why).find(" end") != std::string::npos);
    else CHECK(why == std::string("NOT_BUILT_IN"));
    auto* store = nodes ? atto_event_sourced_store_open_nodes_v1(view(file), why) : atto_event_sourced_store_open_v1(view(file), view(tenant), error);
    CHECK(store);
    CHECK(!atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(nothing), error) && error == std::string("INVALID_NAME"));
    auto* actor = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(key), error);
    CHECK(actor);

    // Nothing works before the start, and the start works once.
    CHECK(said(actor) == "6 0 NOT_OPEN");
    CHECK(atto_event_sourced_next_v1(actor) == 0);
    atto_event_sourced_work_v1(actor);
    CHECK(finish(actor, atto_event_sourced_submit_v1(actor, view("a"), view(deposit))) == "6 0 NOT_OPEN");
    CHECK(finish(actor, atto_event_sourced_open_v1(actor)) == "0 0 ");
    CHECK(finish(actor, atto_event_sourced_open_v1(actor)) == "6 0 ALREADY_OPEN");
    CHECK(finish(actor, atto_event_sourced_submit_v1(actor, view("a"), view(nothing))).rfind("3 0 INVALID_COMMAND", 0) == 0);

    // Without the work there is no result, and doing it twice changes nothing.
    CHECK(atto_event_sourced_submit_v1(actor, view("a"), view(deposit)) == 1);
    CHECK(atto_event_sourced_next_v1(actor) == 1);
    atto_event_sourced_work_v1(actor);
    atto_event_sourced_work_v1(actor);
    CHECK(atto_event_sourced_next_v1(actor) == 0);
    CHECK(said(actor) == "0 2 ");

    // A second owner takes the actor over, and the first one finds out.
    auto* second = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(key), error);
    CHECK(finish(second, atto_event_sourced_open_v1(second)) == "0 2 ");
    CHECK(finish(actor, atto_event_sourced_submit_v1(actor, view("b"), view(deposit))).rfind("4 0 STALE_EPOCH", 0) == 0);

    // An operation that was broken off can be stored or not, so this owner stops.
    CHECK(atto_event_sourced_submit_v1(second, view("b"), view(deposit)) == 1);
    atto_event_sourced_work_v1(second);
    CHECK(finish(second, atto_event_sourced_submit_v1(second, view("c"), view(deposit))) == "6 0 NOT_FINISHED");
    CHECK(finish(second, atto_event_sourced_release_v1(second)) == "0 0 ");
    CHECK(finish(second, atto_event_sourced_release_v1(second)) == "6 0 CLOSED");
    CHECK(finish(second, atto_event_sourced_submit_v1(second, view("c"), view(deposit))) == "6 0 CLOSED");
    atto_event_sourced_actor_free_v1(second);
    atto_event_sourced_actor_free_v1(actor);

    auto* third = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(key), error);
    CHECK(finish(third, atto_event_sourced_open_v1(third)) == "0 3 ");
    atto_event_sourced_store_renew_v1(store);
    atto_event_sourced_actor_free_v1(third);

    // Actors on different threads share the store.
    std::vector<std::thread> threads;
    for (const std::string name : {"one", "two", "three", "four"}) threads.emplace_back([&, name] {
        char why[64];
        auto* mine = atto_event_sourced_actor_new_v1(store, atto_event_sourced_program_v1, view(name), why);
        CHECK(finish(mine, atto_event_sourced_open_v1(mine)) == "0 0 ");
        for (int i = 0; i < 50; ++i)
            CHECK(finish(mine, atto_event_sourced_submit_v1(mine, view("deposit-" + std::to_string(i)), view(deposit))) == "0 " + std::to_string(i + 2) + " ");
        CHECK(finish(mine, atto_event_sourced_release_v1(mine)) == "0 0 ");
        atto_event_sourced_actor_free_v1(mine);
    });
    for (std::thread& thread : threads) thread.join();
    transactions(store);
    CHECK(atto_event_sourced_store_finish_open_v1(store) == 0);
    atto_event_sourced_store_close_v1(store);
    if (!nodes) {
        open_together(file);
        left_open(file, true);
        left_open(file, false);
        several(file);
    }
    std::puts("ok");
}
