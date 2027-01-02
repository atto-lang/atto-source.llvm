// Hosts compiled actors that are saved in a file. tests/saved_actor_host_v1.mjs
// compiles the versions and runs this program:
//   DIRECTORY CARRIERS NAME=PATH:SHA256...     every check
//   crash FILE | check FILE | share NAME FILE | ran FILE    see below
//   crash-arrays FILE NAME=PATH:SHA256... | check-arrays FILE NAME=PATH:SHA256...
#include "oreslang/runtime/AttoDeployControlV1.h"
#include "oreslang/runtime/AttoSavedActorStoreV1.hpp"
#include "oreslang/runtime/AttoSavedActorsV1.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using namespace atto::saved_actor_v1;
namespace {
std::atomic<int> checks = 0; // some tests check on several threads
std::string directory, socket_directory, carriers = "2"; // a socket needs a short path
std::map<std::string, std::pair<std::string, std::string>> images; // path and SHA-256 by name

void need(bool good, const std::string &what) {
    ++checks;
    if (good)
        return;
    std::fprintf(stderr, "FAILED: %s\n  last error: %s\n", what.c_str(), atto_saved_error());
    std::_Exit(1);
}
void same(const std::string &found, const std::string &expected, const std::string &what) {
    need(found == expected, what + "\n  found    " + found + "\n  expected " + expected);
}
std::string new_file() {
    static int files = 0;
    return directory + "/actors-" + std::to_string(++files) + ".db";
}
bool reason(const std::string &part) { return std::string(atto_saved_error()).find(part) != std::string::npos; }

/// A table as a program would use it.
struct Host {
    AttoSavedHostV1 *host = nullptr;
    AttoSavedTableV1 *table = nullptr;
    AttoDeployControlV1 *deploy = nullptr; // set these before `open`
    int64_t remember_ms = 0, lease_ms = 0;
    const char *share_as = nullptr;
    std::string file, actor;
    uint32_t shards;
    std::vector<std::string> sent; // what the sink got
    std::function<int(const std::string &, const std::string &)> sink = [](const auto &, const auto &) { return 0; };

    static int take(void *self, const char *key, const char *id, const AttoSavedValueV1 *value) {
        auto &host = *static_cast<Host *>(self);
        const std::string text = value->kind == ATTO_SAVED_STRING ? std::string(value->text, value->text_bytes) : std::to_string(value->number);
        host.sent.push_back(std::string(key) + " " + id + " " + text);
        return host.sink(key, text);
    }
    uint64_t load(const std::string &version) {
        uint64_t id = 1;
        const auto &[path, sha256] = images.at(version);
        need(atto_saved_load(host, path.c_str(), sha256.c_str(), &id) == ATTO_SAVED_OK, "load " + version);
        return id;
    }
    AttoSavedStatusV1 open(const std::string &version) {
        const AttoSavedTableOptionsV1 options{file.c_str(), "tenant", "test", actor.c_str(), version.empty() ? 1 : load(version), shards, take, this, deploy, nullptr, remember_ms, share_as, lease_ms};
        return atto_saved_table_open(host, &options, &table);
    }
    explicit Host(std::string file_, uint32_t shards_ = 4, const std::string &version = "", std::string actor_ = "Ledger", bool opens = true)
        : file(std::move(file_)), actor(std::move(actor_)), shards(shards_) {
        const char *const options[] = {"--carriers", carriers.c_str()};
        need(atto_saved_open(2, options, &host) == ATTO_SAVED_OK, "the host opens");
        if (opens)
            need(open(version) == ATTO_SAVED_OK, "the table opens");
    }
    Host(const Host &) = delete;
    ~Host() { atto_saved_close(host); }

    AttoSavedStatusV1 tell(const std::string &key, const std::string &id, const std::string &text) {
        const AttoSavedValueV1 value{ATTO_SAVED_STRING, 0, text.data(), text.size()};
        return atto_saved_tell(table, key.c_str(), id.c_str(), &value);
    }
    /// Runs until no shard has work. The keys that stopped.
    std::set<std::string> run() {
        std::set<std::string> stopped;
        for (uint32_t shard = 0; shard < shards; ++shard)
            for (;;) {
                const char *key = nullptr;
                const auto status = atto_saved_dispatch(table, shard, &key);
                if (status == ATTO_SAVED_IDLE)
                    break;
                need(status == ATTO_SAVED_OK || status == ATTO_SAVED_STOPPED, "dispatch");
                if (status == ATTO_SAVED_STOPPED)
                    stopped.insert(key);
            }
        return stopped;
    }
    uint32_t shard(const std::string &key) {
        uint32_t found = 0;
        need(atto_saved_shard(table, key.c_str(), &found) == ATTO_SAVED_OK, "the shard of " + key);
        return found;
    }
    AttoSavedStatusV1 move_all(uint64_t version, uint64_t from) {
        for (uint32_t shard = 0; shard < shards; ++shard) {
            uint64_t epoch = from;
            if (const auto status = atto_saved_move(table, shard, version, &epoch); status != ATTO_SAVED_OK)
                return status;
            need(epoch == from + 1, "the new epoch");
        }
        return ATTO_SAVED_OK;
    }
};

const char *const ledger = "let log:String;let count:int;let odd:bool;";
// tests/fixtures/saved-actors-v1/notes-state-v1.hex
const char *const notes_state = "4154544F41533031000000050005746F74616C083FB999999999999A00046D61726B04000653636F726564083FA999999999999A000577"
                                "6F72647306030000000200000002C3A900000000000473756D7306080000000280000000000000003FB999999999999A00056974656D73"
                                "0700030005707269636508000000013FF000000000000000067469636B656402000000010100057469746C65030000000100000004C3A9"
                                "213F";
const char *const renamed = "let history:String;let total:int;let odd:bool;let tag:String;";
struct Seen {
    std::string state; // the fields, separated by blanks
    int64_t version = 0;
    size_t waiting = 0;
};
/// Reads the file as another program would. It takes the key from its owner.
Seen read(const std::string &file, const std::string &key, const char *contract = ledger, const char *actor = "Ledger") {
    Store store(file);
    Store::Transaction reading(store);
    const auto found = store.activate({"tenant", "test", actor, key});
    const auto state = State::read(actor, contract);
    same(found.saved.schema, state.schema, "the schema of " + key);
    need(store.description(state.schema) == state.descriptor, "its description");
    Seen seen{"", found.saved.version, found.inbox.size()};
    for (const auto &value : decode(state.fields, found.saved.state)) {
        for (const auto &cell : value.cells)
            seen.state += cell.text.empty() ? std::to_string(cell.number) + " " : cell.text + " ";
        for (const auto &column : value.columns) {
            for (const auto number : column.numbers)
                seen.state += std::to_string(number) + " ";
            for (const auto &text : column.texts)
                seen.state += text + " ";
        }
        seen.state += value.columns.empty() ? "" : "/ ";
    }
    return seen; // not committed, so the epoch stays as well
}
void is(const std::string &file, const std::string &key, const std::string &state, size_t waiting, const char *contract = ledger) {
    const auto seen = read(file, key, contract);
    same(seen.state + "+" + std::to_string(seen.waiting), state + " +" + std::to_string(waiting), "the state of " + key);
}

void one_key_outlives_its_host() {
    const auto file = new_file();
    {
        Host h(file);
        need(h.tell("a", "1", "one") == ATTO_SAVED_OK && h.tell("a", "1", "one") == ATTO_SAVED_DUPLICATE, "a message is accepted once");
        need(h.tell("a", "1", "other") == ATTO_SAVED_ERROR && reason("other contents"), "another message with this ID");
        is(file, "a", "start, 0 0", 1);
        need(h.run().empty(), "nothing stops");
        is(file, "a", "start,one, 1 1", 0);
        need(h.tell("a", "1", "one") == ATTO_SAVED_DUPLICATE && h.tell("a", "2", "two") == ATTO_SAVED_OK, "after it ran");
    }
    Host h(file);
    need(h.run().empty(), "the table does not look for keys itself");
    is(file, "a", "start,one, 1 1", 1);
    need(atto_saved_resume(h.table, "a", 0) == ATTO_SAVED_OK && atto_saved_resume(h.table, "nobody", 0) == ATTO_SAVED_OK, "resume");
    need(h.run().empty(), "the message that waited runs");
    is(file, "a", "start,one,two, 2 0", 0);
    need(read(file, "a").version == 2, "a version for each message");
}
void a_failure_stops_one_key() {
    const auto file = new_file();
    Host h(file, 1);
    for (const auto *text : {"one", "panic", "three"})
        need(h.tell("a", text, text) == ATTO_SAVED_OK, "accepted");
    need(h.tell("b", "1", "one") == ATTO_SAVED_OK && h.tell("c", "1", "spawn") == ATTO_SAVED_OK, "accepted");
    need(h.run() == std::set<std::string>{"a", "c"}, "one panics, and one tries to start an actor");
    need(atto_saved_key(h.table, "a") == ATTO_SAVED_STOPPED && reason("the receive failed"), "the reason");
    need(atto_saved_key(h.table, "b") == ATTO_SAVED_OK, "the other key");
    is(file, "a", "start,one, 1 1", 2);
    is(file, "b", "start,one, 1 1", 0);
    is(file, "c", "start, 0 0", 1);
    need(h.tell("a", "four", "four") == ATTO_SAVED_OK && h.run().empty(), "a stopped key accepts messages and does not run");
    need(atto_saved_resume(h.table, "a", 0) == ATTO_SAVED_OK && h.run() == std::set<std::string>{"a"}, "the same again");
    need(atto_saved_resume(h.table, "a", 1) == ATTO_SAVED_OK && h.run().empty(), "without the message");
    is(file, "a", "start,one,three,four, 3 1", 0);
    for (int i = 0; i < 5; ++i) // an ordinary actor would give up
        need(h.tell("d", "x" + std::to_string(i), "panic") == ATTO_SAVED_OK && !h.run().empty() && atto_saved_resume(h.table, "d", 1) == ATTO_SAVED_OK, "again and again");
    need(h.tell("d", "1", "one") == ATTO_SAVED_OK && h.run().empty(), "and it still runs");
    is(file, "d", "start,one, 1 1", 0);
    need(h.tell("e", "1", "one") == ATTO_SAVED_OK && h.tell("e", "2", "throw") == ATTO_SAVED_OK && h.tell("e", "3", "three") == ATTO_SAVED_OK, "accepted");
    need(h.run() == std::set<std::string>{"e"} && atto_saved_key(h.table, "e") == ATTO_SAVED_STOPPED && reason("the receive failed"), "one throws, after its task has cleaned up");
    is(file, "e", "start,one, 1 1", 2);
    need(atto_saved_resume(h.table, "e", 1) == ATTO_SAVED_OK && h.run().empty(), "and the next message runs");
    is(file, "e", "start,one,three, 2 0", 0);
}
void waiting_holds_no_thread() {
    const auto file = new_file();
    Host h(file, 8);
    std::vector<std::string> keys;
    std::set<uint32_t> used;
    for (int i = 0; keys.size() < 8; ++i)
        if (const auto key = "k" + std::to_string(i); used.insert(h.shard(key)).second)
            keys.push_back(key);
    for (const auto &key : keys)
        need(h.tell(key, "1", "wait") == ATTO_SAVED_OK, "accepted");
    for (uint32_t shard = 0; shard < 8; ++shard)
        need(atto_saved_start(h.table, shard) == ATTO_SAVED_OK, "all start before one ends");
    need(atto_saved_start(h.table, 0) == ATTO_SAVED_BUSY && atto_saved_finish(h.table, 0, 0, nullptr) == ATTO_SAVED_BUSY, "it still waits");
    uint64_t epoch = 1;
    need(atto_saved_move(h.table, 0, 1, &epoch) == ATTO_SAVED_OK, "to the same version");
    for (const auto &key : keys) {
        const char *done = nullptr;
        need(atto_saved_finish(h.table, h.shard(key), -1, &done) == ATTO_SAVED_OK && key == done, "finished");
        is(file, key, "start,wait, 1 1", 0);
    }
    need(atto_saved_finish(h.table, 0, -1, nullptr) == ATTO_SAVED_IDLE, "nothing was started");
}
void closing_drops_what_runs() {
    const auto file = new_file();
    const auto began = std::chrono::steady_clock::now();
    {
        Host h(file);
        need(h.tell("a", "1", "long") == ATTO_SAVED_OK && atto_saved_start(h.table, h.shard("a")) == ATTO_SAVED_OK, "a minute's work");
        need(h.tell("a", "2", "two") == ATTO_SAVED_OK, "another one waits");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    need(std::chrono::steady_clock::now() - began < std::chrono::seconds(20), "closing does not wait for it");
    is(file, "a", "start, 0 0", 2);
}
void many_keys_and_threads() {
    const auto file = new_file();
    Host h(file, 8);
    const int keys = 120, messages = 5;
    std::vector<std::thread> threads;
    std::atomic<int> told{0};
    const auto began = std::chrono::steady_clock::now();
    for (int t = 0; t < 4; ++t)
        threads.emplace_back([&, t] {
            for (int n = 0; n < messages; ++n)
                for (int i = t; i < keys; i += 4) {
                    need(h.tell("k" + std::to_string(i), std::to_string(n), std::to_string(n)) == ATTO_SAVED_OK, "accepted");
                    ++told;
                    (void)atto_saved_dispatch(h.table, static_cast<uint32_t>(i % 8), nullptr);
                }
            while (told < keys * messages)
                std::this_thread::yield();
            for (uint32_t shard = 0; shard < 8; ++shard)
                for (;;) {
                    const auto status = atto_saved_dispatch(h.table, shard, nullptr);
                    need(status != ATTO_SAVED_STOPPED && status != ATTO_SAVED_ERROR, "dispatch");
                    if (status == ATTO_SAVED_IDLE)
                        break;
                    if (status == ATTO_SAVED_BUSY)
                        std::this_thread::yield();
                }
        });
    for (auto &thread : threads)
        thread.join();
    const std::chrono::duration<double> took = std::chrono::steady_clock::now() - began;
    std::printf("%d messages to %d keys: %.2f s\n", keys * messages, keys, took.count());
    for (int i = 0; i < keys; ++i)
        is(file, "k" + std::to_string(i), "start,0,1,2,3,4, 5 1", 0);
}
void versions_take_over() {
    const auto file = new_file();
    Host h(file);
    const auto v2 = h.load("V2"), fails = h.load("Fails");
    for (const auto *key : {"a", "b", "c"})
        need(h.tell(key, "1", "one") == ATTO_SAVED_OK, "accepted");
    need(h.run().empty(), "the first version");
    uint64_t epoch = 7;
    need(atto_saved_move(h.table, 0, v2, &epoch) == ATTO_SAVED_STALE_EPOCH, "a stale epoch");
    for (const auto &[version, why] : {std::pair{"Lost", "count is gone"}, {"OneWay", "could not take over"}, {"More", "extra is gone"}, {"Numbers", "different types of messages"}}) {
        epoch = 1;
        need(atto_saved_move(h.table, 0, h.load(version), &epoch) == ATTO_SAVED_ERROR && reason(why) && epoch == 1, version);
    }
    need(h.move_all(v2, 1) == ATTO_SAVED_OK, "to the second version");
    need(h.tell("a", "2", "two") == ATTO_SAVED_OK && h.run().empty(), "its block converts the state");
    is(file, "a", "start,one,two, 2 0 v2", 0, renamed);
    is(file, "b", "start,one, 1 1", 0);
    const char *last = nullptr;
    uint32_t converted = 0, stopped = 0;
    need(atto_saved_convert(h.table, nullptr, 1, &last, &converted, &stopped) == ATTO_SAVED_OK && std::string(last) == "b" && converted == 1, "b");
    const std::string after = last;
    need(atto_saved_convert(h.table, after.c_str(), 10, &last, &converted, &stopped) == ATTO_SAVED_OK && !last && converted == 1 && !stopped, "c");
    is(file, "c", "start,one, 1 1 v2", 0, renamed);
    need(h.move_all(1, 2) == ATTO_SAVED_OK && h.tell("a", "3", "three") == ATTO_SAVED_OK && h.run().empty(), "and back");
    is(file, "a", "start,one,two,three, 3 1", 0);
    need(h.move_all(fails, 3) == ATTO_SAVED_OK, "a block that fails for some");
    need(h.tell("a", "4", "four") == ATTO_SAVED_OK && h.tell("b", "2", "two") == ATTO_SAVED_OK, "accepted");
    need(h.run() == std::set<std::string>{"a"} && atto_saved_key(h.table, "a") == ATTO_SAVED_STOPPED && reason("migration block failed"), "it stops a");
    is(file, "a", "start,one,two,three, 3 1", 1);
    is(file, "b", "start,one,two, 2 0 v2", 0, renamed);
    need(h.move_all(1, 4) == ATTO_SAVED_OK && atto_saved_retry(h.table, v2) == 0 && atto_saved_retry(h.table, fails) == 1, "back again");
    need(h.run().empty(), "a goes on");
    is(file, "a", "start,one,two,three,four, 4 0", 0);
}
void a_later_version_opens_the_file() {
    const auto file = new_file();
    {
        Host h(file);
        need(h.tell("a", "1", "one") == ATTO_SAVED_OK && h.run().empty(), "the first version");
    }
    {
        Host h(file, 4, "More");
        need(h.tell("a", "2", "two") == ATTO_SAVED_OK && h.run().empty(), "a version with another field");
        is(file, "a", "start,one,two, 2 0 7 new", 0, "let log:String;let count:int;let odd:bool;let extra:int;let word:String;");
        need(h.tell("a", "3", "panic") == ATTO_SAVED_OK && h.run().size() == 1, "one message waits");
    }
    for (const auto &[version, why] : {std::pair{"", "extra is gone"}, {"Lost", "count is gone"}, {"Numbers", "extra is gone"}, {"Init", "constructor arguments"}}) {
        Host h(file, 4, "", "Ledger", false);
        need(h.open(version) == ATTO_SAVED_ERROR && reason(why), std::string("refused: ") + version);
    }
    const auto other = new_file();
    {
        Host h(other);
        need(h.tell("a", "1", "one") == ATTO_SAVED_OK, "a text waits");
    }
    Host h(other, 4, "", "Ledger", false);
    need(h.open("Numbers") == ATTO_SAVED_ERROR && reason("messages wait"), "a version that receives int");
    need(h.open("OneWay") == ATTO_SAVED_OK && atto_saved_resume(h.table, "a", 0) == ATTO_SAVED_OK && h.run().empty(), "one without a way back");
    is(other, "a", "start,one, 1 1 v2", 0, renamed);
}
void a_state_type_that_is_not_loaded() {
    // Only the description in the file says what fields these bytes have.
    const auto file = new_file();
    {
        Host h(file, 4, "V2");
        need(h.tell("a", "1", "one") == ATTO_SAVED_OK && h.run().empty(), "the second version");
    }
    Host h(file, 4, "", "Ledger", false);
    need(h.open("") == ATTO_SAVED_ERROR && reason("history is gone"), "its way back is not loaded");
}
/// As Java or .NET would. It leaves two outputs, 7 and "out".
void another_program_saves(const std::string &file, const std::string &key, const std::string &message) {
    Store store(file);
    Store::Transaction turn(store);
    const Address at{"tenant", "test", "Ledger", key};
    (void)store.enqueue(at, {message, encode(Mail{Mail::Kind::text, 0, message})});
    const auto taken = store.activate(at);
    store.save_turn(at, message, {taken.saved.schema, taken.saved.version + 1, taken.saved.state}, taken.saved.schema,
                    {{message + "/0", encode(Mail{Mail::Kind::number, 7, ""})}, {message + "/1", encode(Mail{Mail::Kind::text, 0, "out"})}});
    turn.commit();
}
void outputs_of_another_program_arrive() {
    const auto file = new_file();
    Host h(file);
    need(h.tell("a", "1", "one") == ATTO_SAVED_OK && h.run().empty(), "a key");
    another_program_saves(file, "a", "x");
    need(h.tell("a", "2", "two") == ATTO_SAVED_OK && h.run() == std::set<std::string>{"a"}, "this table no longer owns the key");
    need(atto_saved_key(h.table, "a") == ATTO_SAVED_STOPPED && reason("no longer owns"), "the reason");
    h.sink = [&](const auto &, const std::string &text) { return text == "7" ? 0 : 1; };
    need(atto_saved_resume(h.table, "a", 0) == ATTO_SAVED_OK && h.run() == std::set<std::string>{"a"}, "the sink takes one only");
    h.sent.clear();
    h.sink = [&](const std::string &key, const std::string &text) { // an output becomes a message to two keys
        need(h.tell(key, "from " + text, text) == ATTO_SAVED_OK && h.tell("b", "from " + text, text) == ATTO_SAVED_OK, "the sink tells");
        need(atto_saved_dispatch(h.table, h.shard(key), nullptr) == ATTO_SAVED_BUSY, "its shard is busy");
        return 0;
    };
    need(atto_saved_resume(h.table, "a", 0) == ATTO_SAVED_OK && h.run().empty() && h.run().empty(), "and now the other one");
    need(h.sent == std::vector<std::string>{"a x/1 out"}, "once");
    is(file, "a", "start,one,two,out, 3 1", 0);
    is(file, "b", "start,out, 1 1", 0);
}
void outputs_go_to_the_sink() {
    const auto file = new_file();
    using Sent = std::vector<std::string>;
    {
        Host h(file, 4, "Durable");
        need(h.tell("a", "1", "one") == ATTO_SAVED_OK && h.tell("a", "2", "late") == ATTO_SAVED_OK && h.run().empty(), "two messages");
        need(h.sent == Sent{"a 1/0 one", "a 1/1 10", "a 1/2 1", "a 2/0 late", "a 2/1 10", "a 2/2 0", "a 2/3 later"}, "their outputs, in order");
        h.sent.clear();
        need(h.tell("a", "3", "panic") == ATTO_SAVED_OK && h.run() == std::set<std::string>{"a"} && h.sent.empty(), "a receive that fails has none");
        need(atto_saved_resume(h.table, "a", 1) == ATTO_SAVED_OK && h.run().empty() && h.sent.empty(), "nor when its message is dropped");
        h.sink = [&](const std::string &key, const std::string &text) { // an output becomes messages, also to its own key
            need(text != "four" || (h.tell(key, "own", "five") == ATTO_SAVED_OK && h.tell("b", "other", "six") == ATTO_SAVED_OK), "the sink tells");
            need(atto_saved_dispatch(h.table, h.shard(key), nullptr) == ATTO_SAVED_BUSY, "its shard is busy");
            return 0;
        };
        need(h.tell("a", "4", "four") == ATTO_SAVED_OK && h.run().empty() && h.run().empty(), "a message that makes others");
        need(h.sent.size() == 9 && h.sent[3] == "a own/0 five", "the message to its own key comes after its outputs");
        // A saved turn stands although the sink refuses its output.
        h.sent.clear();
        h.sink = [](const auto &, const std::string &text) { return text == "10" ? 1 : 0; };
        need(h.tell("a", "7", "seven") == ATTO_SAVED_OK && h.tell("a", "8", "eight") == ATTO_SAVED_OK && h.run() == std::set<std::string>{"a"}, "the sink refuses");
        need(atto_saved_key(h.table, "a") == ATTO_SAVED_STOPPED && reason("not delivered: 7/1"), "the reason");
        is(file, "a", "start,one,late,four,five,seven, 5 1", 1);
    }
    {
        Host h(file, 4, "Durable");
        need(atto_saved_resume(h.table, "a", 0) == ATTO_SAVED_OK && h.run().empty(), "another host goes on");
        need(h.sent == Sent{"a 7/1 10", "a 7/2 0", "a 8/0 eight", "a 8/1 10", "a 8/2 0"}, "with the outputs that are left");
        need(h.move_all(1, 1) == ATTO_SAVED_OK, "a version that is not durable can take over");
        is(file, "a", "start,one,late,four,five,seven,eight, 6 0", 0);
    }
    // Without a sink the key stops; the output waits in the file.
    Host h(new_file(), 1, "Durable");
    AttoSavedTableV1 *silent = nullptr;
    const auto other = new_file();
    const AttoSavedTableOptionsV1 options{other.c_str(), "tenant", "test", "Ledger", h.load("Durable"), 1, nullptr, nullptr, nullptr, nullptr, 0, nullptr, 0};
    const AttoSavedValueV1 one{ATTO_SAVED_STRING, 0, "one", 3};
    need(atto_saved_table_open(h.host, &options, &silent) == ATTO_SAVED_OK && atto_saved_tell(silent, "a", "1", &one) == ATTO_SAVED_OK, "a table without a sink");
    need(atto_saved_dispatch(silent, 0, nullptr) == ATTO_SAVED_STOPPED && reason("not delivered: 1/0"), "nobody took it");
    Host early(new_file(), 1, "EarlyOutput");
    need(early.tell("a", "1", "one") == ATTO_SAVED_ERROR && reason("on_start failed") && early.sent.empty(), "on_start has no message for an output");
}
/// The endpoint of `atto deploy`, and what its client says, all on this thread.
struct Endpoint {
    AttoDeployControlV1 *control = nullptr;
    std::string path = socket_directory + "/s", reply;
    explicit Endpoint(const std::string &store = "") {
        need(atto_deploy_control_open_v1(path.c_str(), &control) == ATTO_DEPLOY_OK, "the endpoint opens");
        need(store.empty() || atto_deploy_control_use_store_v1(control, store.c_str(), "build-1") == ATTO_DEPLOY_OK, "its store");
    }
    Endpoint(const Endpoint &) = delete;
    ~Endpoint() { (void)atto_deploy_control_close_v1(control); }
    int ask(const std::string &body) {
        const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        path.copy(address.sun_path, sizeof address.sun_path - 1);
        const auto line = "atto-deploy-control/1\t" + body + "\n";
        need(connect(fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0 && write(fd, line.data(), line.size()) == ssize_t(line.size()), "a request");
        for (int i = 0; i < 400 && atto_deploy_control_poll_v1(control, 5) == 0; ++i) {}
        reply.clear();
        char part[1024];
        for (ssize_t n; (n = ::read(fd, part, sizeof part)) > 0;)
            reply.append(part, static_cast<size_t>(n));
        ::close(fd);
        need(reply.size() > 22 && reply.compare(reply.size() - 4, 4, "end\n") == 0, "a reply");
        return std::stoi(reply.substr(22));
    }
    std::string field(const std::string &name) const {
        const auto at = reply.find("\n" + name + "\t");
        if (at == reply.npos)
            return "";
        const auto from = at + name.size() + 2;
        return reply.substr(from, reply.find('\n', from) - from);
    }
    /// Asks for a change, in the epoch of this moment.
    int change(const std::string &verb, const std::string &rest = "") {
        need(ask("inspect") == 0, "inspect");
        const auto epoch = field("epoch");
        need(ask("issue\tLedger") == 0, "issue");
        auto id = field("operation");
        id[id.find(':')] = '\t';
        return ask(verb + "\tLedger\t" + id + (verb == "canary-cancel" ? "" : "\t" + epoch) + (rest.empty() ? "" : "\t" + rest));
    }
    int stage(const std::string &version) {
        const auto &[image, sha256] = images.at(version);
        return change("stage", sha256 + "\t" + image);
    }
    /// Polls until the last reply to inspect has this line.
    bool becomes(const std::string &name, const std::string &value) {
        for (int i = 0; i < 1000; ++i) {
            need(ask("inspect") == 0, "inspect");
            if (field(name) == value)
                return true;
            (void)atto_deploy_control_poll_v1(control, 5);
        }
        std::fprintf(stderr, "%s", reply.c_str());
        return false;
    }
};
uint64_t measured(Host &h, const std::string &name) {
    const char *text = nullptr;
    need(atto_saved_metrics(h.table, &text) == ATTO_SAVED_OK, "metrics");
    const auto found = ("\n" + std::string(text)).find("\natto_durable_" + name + "{actor=\"Ledger\"");
    need(found != std::string::npos, name);
    return std::stoull(std::string(text).substr(std::string(text).find("} ", found) + 2));
}
void the_report_shows_what_waits() {
    const auto file = new_file();
    Host h(file, 4, "Durable");
    const char *key = "";
    need(atto_saved_next_stopped(h.table, nullptr, &key) == ATTO_SAVED_OK && !key, "none has stopped");
    need(h.tell("a", "1", "one") == ATTO_SAVED_OK && h.tell("b", "1", "panic") == ATTO_SAVED_OK && h.tell("b", "2", "two") == ATTO_SAVED_OK && h.run() == std::set<std::string>{"b"}, "b stops");
    h.sink = [](const auto &, const auto &) { return 1; };
    need(h.tell("c", "1", "one") == ATTO_SAVED_OK && h.run() == std::set<std::string>{"c"}, "c stops");
    need(measured(h, "shards") == 4 && measured(h, "keys_active") == 1 && measured(h, "keys_stopped") == 2, "keys");
    need(measured(h, "messages_waiting") == 2 && measured(h, "outputs_waiting") == 3 && measured(h, "removal_failing") == 0, "what waits");
    need(measured(h, "messages_run_total") == 2 && measured(h, "key_stops_total") == 2, "what the version did");
    // 4 accepted, 2 run, and the 3 outputs of a delivered
    need(measured(h, "save_seconds_count") == 9 && measured(h, "saves_failed_total") == 0, "saves");
    need(atto_saved_next_stopped(h.table, nullptr, &key) == ATTO_SAVED_STOPPED && std::string(key) == "b" && reason("the receive failed"), "the first");
    const std::string b = key;
    need(atto_saved_next_stopped(h.table, b.c_str(), &key) == ATTO_SAVED_STOPPED && std::string(key) == "c" && reason("not delivered: 1/0"), "the next");
    need(atto_saved_next_stopped(h.table, "c", &key) == ATTO_SAVED_OK && !key, "no more");
    h.sink = [](const auto &, const auto &) { return 0; };
    need(atto_saved_resume(h.table, "b", 1) == ATTO_SAVED_OK && atto_saved_resume(h.table, "c", 0) == ATTO_SAVED_OK && h.run().empty(), "both go on");
    need(measured(h, "keys_stopped") + measured(h, "messages_waiting") + measured(h, "outputs_waiting") == 0, "nothing waits");
}
void old_receipts_are_removed() {
    const auto file = new_file();
    const auto count = [&](const char *table) {
        sqlite3 *db = nullptr;
        sqlite3_stmt *query = nullptr;
        need(sqlite3_open(file.c_str(), &db) == SQLITE_OK && sqlite3_prepare_v2(db, (std::string("SELECT count(*) FROM ") + table).c_str(), -1, &query, nullptr) == SQLITE_OK && sqlite3_step(query) == SQLITE_ROW, "a count");
        const auto found = sqlite3_column_int64(query, 0);
        sqlite3_finalize(query);
        sqlite3_close(db);
        return found;
    };
    const auto wait = [] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); };
    {
        Host h(file); // for 7 days
        for (int i = 0; i < 300; ++i)
            need(h.tell("k" + std::to_string(i % 7), std::to_string(i), "x") == ATTO_SAVED_OK, "accepted");
        need(h.run().empty() && h.tell("k0", "0", "x") == ATTO_SAVED_DUPLICATE, "a repeat");
        another_program_saves(file, "k1", "out"); // leaves two outputs
    }
    wait();
    Host h(file, 4, "", "Ledger", false);
    h.remember_ms = 1;
    need(h.open("") == ATTO_SAVED_OK && h.run().empty() && h.tell("k2", "waits", "x") == ATTO_SAVED_OK, "a table that forgets at once");
    for (int i = 0; i < 4; ++i, wait())
        need(atto_saved_start(h.table, (h.shard("k2") + 1) % 4) == ATTO_SAVED_IDLE, "no work");
    need(count("durable_inbox") == 2 && count("durable_outbox") == 2, "left: one that waits, and one whose outputs wait");
    need(atto_saved_resume(h.table, "k1", 0) == ATTO_SAVED_OK && h.run().empty() && h.sent.size() == 2, "both are done");
    for (int i = 0; i < 4; ++i, wait())
        need(h.run().empty(), "no work");
    need(count("durable_inbox") == 0 && count("durable_outbox") == 0, "none is left");
    need(h.tell("k0", "0", "x") == ATTO_SAVED_OK, "this ID is new again");
}
/// A table whose shards are shared with others on the same file.
struct Sharer : Host {
    Sharer(const std::string &file_, const char *name, int64_t lease, uint32_t shards_ = 9) : Host(file_, shards_, "", "Ledger", false) {
        share_as = name;
        lease_ms = lease;
        need(open("") == ATTO_SAVED_OK, "a shared table opens");
    }
    uint32_t has() {
        uint32_t count = 0;
        for (uint32_t i = 0; i < shards; ++i)
            count += atto_saved_runs(table, i);
        return count;
    }
    /// What a host does again and again.
    void turn() {
        need(atto_saved_share(table) == ATTO_SAVED_OK, "share");
        for (uint32_t i = 0; i < shards; ++i) {
            const auto status = atto_saved_dispatch(table, i, nullptr);
            need(status == ATTO_SAVED_OK || status == ATTO_SAVED_IDLE || status == ATTO_SAVED_NOT_OWNER, "no key stops");
        }
    }
};
void until(const std::function<bool()> &done, const std::string &what, std::initializer_list<Sharer *> hosts) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!done()) {
        need(std::chrono::steady_clock::now() < end, what);
        for (auto *const host : hosts)
            host->turn();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}
void processes_share_the_shards() {
    constexpr int64_t lease = 600, longer = 300'000; // than this test may take
    const auto file = new_file();
    std::vector<std::string> keys;
    for (int i = 0; i < 24; ++i)
        keys.push_back("k" + std::to_string(i));
    const auto all = [&](const std::string &log, int count) {
        return [&, log, count] {
            return std::all_of(keys.begin(), keys.end(), [&](const auto &key) { return read(file, key).state == "start," + log + " " + std::to_string(count) + " " + std::to_string(count % 2) + " "; });
        };
    };
    auto a = std::make_unique<Sharer>(file, "a", lease);
    Sharer b(file, "b", lease);
    need(atto_saved_start(a->table, 0) == ATTO_SAVED_NOT_OWNER && a->has() == 0, "before it has shards");
    need(atto_saved_share(a->table) == ATTO_SAVED_OK && a->has() == 9, "alone");
    need(atto_saved_share(b.table) == ATTO_SAVED_OK && b.has() == 0, "a has all");
    need(atto_saved_resume(b.table, "k0", 0) == ATTO_SAVED_NOT_OWNER, "only the owner continues a key");
    // b accepts messages for shards of a, between those that a accepts.
    for (const auto &key : keys)
        need(a->tell(key, "0", "a") == ATTO_SAVED_OK && b.tell(key, "1", "b") == ATTO_SAVED_OK && b.tell(key, "0", "a") == ATTO_SAVED_DUPLICATE && a->tell(key, "2", "c") == ATTO_SAVED_OK, "accepted");
    until(all("a,b,c,", 3), "a runs all", {a.get()});
    until([&] { return a->has() + b.has() == 9 && a->has() >= 4 && b.has() >= 4; }, "both have a part", {a.get(), &b});
    {
        Sharer other(file, "c", lease, 8);
        need(atto_saved_share(other.table) == ATTO_SAVED_ERROR && reason("into 9 shards, not 8"), "another number of shards");
    }

    // a stands still after one more message, and its lease ends. b runs the rest, also that message.
    const auto of_a = [&](const std::string &key) { return atto_saved_runs(a->table, a->shard(key)) == 1; };
    const auto slow = *std::find_if(keys.begin(), keys.end(), of_a);
    need(a->tell(slow, "3", "wait") == ATTO_SAVED_OK && atto_saved_start(a->table, a->shard(slow)) == ATTO_SAVED_OK, "a starts it");
    for (const auto &key : keys)
        need(key == slow || b.tell(key, "3", "wait") == ATTO_SAVED_OK, "b accepts");
    until(all("a,b,c,wait,", 4), "b runs all", {&b});
    need(atto_saved_share(b.table) == ATTO_SAVED_OK && b.has() == 9 && a->has() == 0, "b has all"); // its lease may have ended, too
    need(atto_saved_finish(a->table, a->shard(slow), -1, nullptr) == ATTO_SAVED_NOT_OWNER, "a saves nothing any more");
    need(atto_saved_key(a->table, slow.c_str()) == ATTO_SAVED_OK, "and the key has not stopped");

    // It comes back. Then it learns that a shard is lost while a message runs there, and stops it.
    until([&] { return a->has() >= 4; }, "a is back", {a.get(), &b});
    const auto stuck = *std::find_if(keys.begin(), keys.end(), of_a);
    need(a->tell(stuck, "4", "long") == ATTO_SAVED_OK && atto_saved_start(a->table, a->shard(stuck)) == ATTO_SAVED_OK, "one minute");
    const auto began = std::chrono::steady_clock::now();
    while (b.has() != 9) {
        need(std::chrono::steady_clock::now() - began < std::chrono::seconds(30), "b has all again");
        need(atto_saved_share(b.table) == ATTO_SAVED_OK, "b");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    need(atto_saved_share(a->table) == ATTO_SAVED_OK && atto_saved_finish(a->table, a->shard(stuck), -1, nullptr) == ATTO_SAVED_NOT_OWNER, "it was stopped");
    need(std::chrono::steady_clock::now() - began < std::chrono::seconds(50), "before its time");
    need(read(file, stuck).waiting == 1 && read(file, stuck).state == "start,a,b,c,wait, 4 0 ", "nothing of it is saved");

    // The next one does not wait for the lease of one that ended.
    const auto next = new_file();
    a = std::make_unique<Sharer>(next, "first", longer);
    need(atto_saved_share(a->table) == ATTO_SAVED_OK && a->has() == 9 && a->tell("k", "0", "a") == ATTO_SAVED_OK, "the first has all");
    a.reset();
    Sharer second(next, "second", 0);
    need(atto_saved_share(second.table) == ATTO_SAVED_OK && second.has() == 9, "the second has all");
    second.turn();
    need(read(next, "k").waiting == 0, "and runs what waited");

    Host alone(next);
    need(atto_saved_share(alone.table) == ATTO_SAVED_ERROR && reason("without share_as"), "a table that does not share");
    alone.share_as = "short";
    alone.lease_ms = 99;
    need(alone.open("") == ATTO_SAVED_ERROR && reason("100 ms"), "a lease that is too short");
}
void deploys_change_the_version() {
    const auto file = new_file(), store = socket_directory + "/store" + carriers;
    need(mkdir(store.c_str(), 0700) == 0, "a directory for the store");
    std::vector<std::string> keys; // two for each of the 4 shards, in order
    {
        Host h(file, 4, "", "Ledger", false);
        Endpoint atto(store); // it closes before the host
        h.deploy = atto.control;
        need(h.open("") == ATTO_SAVED_OK, "a table that deploys reach");
        for (uint32_t shard = 0; shard < 4; ++shard)
            for (int i = 0, found = 0; found < 2; ++i)
                if (const auto key = "k" + std::to_string(i); h.shard(key) == shard) {
                    keys.push_back(key);
                    ++found;
                }
        const auto tell_all = [&](const std::string &text) {
            for (const auto &key : keys)
                need(h.tell(key, text, text) == ATTO_SAVED_OK, "accepted");
        };
        tell_all("one");
        need(h.run().empty(), "the first version");
        need(atto.ask("inspect") == 0 && atto.field("member_kind") == "shard" && atto.field("members") == "4" && atto.field("stable") == "host", atto.reply);
        const auto code = atto.field("stable_code");
        need(code.size() == 64 && atto.field("main_code").size() == 64, atto.reply);

        // Versions that cannot continue the actors, or not be taken back.
        need(atto.stage("Lost") == ATTO_DEPLOY_INCOMPATIBLE && atto.field("reason").find("count is gone") != std::string::npos, atto.reply);
        need(atto.stage("OneWay") == ATTO_DEPLOY_INCOMPATIBLE && atto.field("reason").find("could not take over") != std::string::npos, atto.reply);
        need(atto.stage("Counter") == ATTO_DEPLOY_INVALID_ARTIFACT, atto.reply);
        need(atto.change("stage", images.at("V2").second + "\t" + images.at("V2").first + "\targument:1") == ATTO_DEPLOY_INVALID_ARGUMENT, atto.reply);

        // Half of the shards try the second version, and then go back.
        need(atto.stage("V2") == 0 && atto.change("traffic", "5000") == 0 && atto.field("on_candidate") == "2", atto.reply);
        need(atto.ask("inspect") == 0 && atto.field("stable_code") == code && atto.field("candidate_code").size() == 64 && atto.field("candidate_code") != code, atto.reply);
        need(atto.change("compare", "10\t1") == ATTO_DEPLOY_INVALID_ARGUMENT && atto.field("reason") == "the versions of saved actors cannot be compared", atto.reply);
        need(atto.ask("inspect") == 0 && atto.field("candidate_code").size() == 64, "a refused compare leaves the candidate: " + atto.reply);
        const auto routing = [&atto] {
            need(atto.ask("inspect") == 0, atto.reply);
            return atto.field("epoch") + ' ' + atto.field("stable") + ' ' + atto.field("candidate") + ' ' + atto.field("candidate_bps") + ' ' + atto.field("on_candidate");
        };
        const auto before = routing();
        need(atto.change("restore", "1000") == ATTO_DEPLOY_INVALID_ARGUMENT && atto.field("reason") == "saved actors keep no state from before an upgrade", atto.reply);
        need(routing() == before, "a refused restore leaves the routing: " + atto.reply);
        tell_all("two");
        need(h.run().empty(), "both versions");
        for (size_t i = 0; i < keys.size(); ++i)
            is(file, keys[i], i < 4 ? "start,one,two, 2 0 v2" : "start,one,two, 2 0", 0, i < 4 ? renamed : ledger);
        need(atto.change("abort") == ATTO_DEPLOY_BUSY && atto.change("traffic", "0") == 0 && atto.change("abort") == 0, atto.reply);
        need(atto.becomes("images", "0"), "it is unloaded after what it saved was converted");
        for (const auto &key : keys)
            is(file, key, "start,one,two, 2 0", 0);

        // A shard that runs a message goes to the new version afterwards.
        const auto &last = keys.back();
        need(atto.stage("Slow") == 0 && h.tell(last, "w", "wait") == ATTO_SAVED_OK && atto_saved_start(h.table, 3) == ATTO_SAVED_OK, "a message runs");
        need(atto.change("traffic", "10000") == 0 && (atto.change("promote") == ATTO_DEPLOY_BUSY ? atto.field("reason") == "1 shards still run a message of the old version" : false), atto.reply);
        need(atto_saved_finish(h.table, 3, -1, nullptr) == ATTO_SAVED_OK && atto.becomes("candidate_unhealthy", "0"), "then it has changed");
        // One that goes back does not wait: the message runs again on the old version.
        need(h.tell(last, "slow", "slow") == ATTO_SAVED_OK && atto_saved_start(h.table, 3) == ATTO_SAVED_OK, "a message that waits for a minute");
        need(atto.change("traffic", "0") == 0 && atto.change("abort") == 0 && atto.stage("V2") == ATTO_DEPLOY_BUSY && atto.field("reason").find("still going back") != std::string::npos, atto.reply);
        need(atto_saved_finish(h.table, 3, 20000, nullptr) == ATTO_SAVED_OK, "it ends at once");
        is(file, last, "start,one,two,wait, 3 1", 1);
        need(h.run().empty(), "it runs on the old version");
        is(file, last, "start,one,two,wait,slow, 4 0", 0);
        need(atto.becomes("images", "0"), "unloaded");
        // Nor for the cleanup after a throw, which would fail at its limit of 5 seconds and stop the key.
        const auto &other = keys[6]; // of the same shard
        need(atto.stage("Slow") == 0 && atto.change("traffic", "10000") == 0, atto.reply);
        need(h.tell(other, "stuck", "stuck") == ATTO_SAVED_OK && atto_saved_start(h.table, 3) == ATTO_SAVED_OK, "a message that throws");
        std::this_thread::sleep_for(std::chrono::milliseconds(500)); // by now its task cleans up
        need(atto_saved_finish(h.table, 3, 0, nullptr) == ATTO_SAVED_BUSY && atto.change("traffic", "0") == 0 && atto.change("abort") == 0, atto.reply);
        need(atto_saved_finish(h.table, 3, 20000, nullptr) == ATTO_SAVED_OK, "it is taken back and has not failed");
        is(file, other, "start,one,two, 2 0", 1);
        need(h.run().empty(), "it runs on the old version");
        is(file, other, "start,one,two,stuck, 3 1", 0);
        need(atto.becomes("images", "0"), "unloaded");

        // A shard that goes back before its message starts: the sink has the time here.
        need(atto.stage("V2") == 0 && atto.change("traffic", "10000") == 0, atto.reply);
        another_program_saves(file, last, "x");
        need(h.tell(last, "y", "y") == ATTO_SAVED_OK && h.run() == std::set<std::string>{last}, "this table no longer owns the key");
        h.sink = [&](const auto &, const std::string &text) { return text != "7" || atto.change("traffic", "0") == 0 ? 0 : 1; };
        need(atto_saved_resume(h.table, last.c_str(), 0) == ATTO_SAVED_OK && h.run().empty() && atto.change("abort") == 0, atto.reply);
        is(file, last, "start,one,two,wait,slow,y, 5 1", 0);
        need(atto.becomes("images", "0"), "unloaded");

        // A canary that finds a new fault, and one that passes.
        need(atto.stage("Faulty") == 0 && atto.change("canary-start", "2500,10000\t2,60000,0") == 0, atto.reply);
        need(atto.change("traffic", "0") == ATTO_DEPLOY_BUSY && atto.change("canary-continue") == ATTO_DEPLOY_BUSY, "it has its own way");
        need(h.tell(keys[0], "six", "six") == ATTO_SAVED_OK && h.run() == std::set<std::string>{keys[0]}, "it fails");
        need(atto.becomes("canary", "rolled-back") && h.run().empty() && atto_saved_key(h.table, keys[0].c_str()) == ATTO_SAVED_OK, "and the message runs on the old version");
        need(atto.becomes("images", "0"), "unloaded");
        need(atto.stage("V2") == 0 && atto.change("canary-start", "2500,10000\t2,60000,0") == 0 && atto.field("on_candidate") == "1", atto.reply);
        need(atto.ask("inspect") == 0 && atto.field("canary") == "running", "no messages yet");
        tell_all("seven");
        need(h.run().empty() && atto.becomes("candidate_bps", "10000"), "the second step");
        tell_all("eight");
        need(h.run().empty() && atto.becomes("canary", "promoted") && atto.field("stable") == images.at("V2").second, atto.reply);
        need(atto.change("canary-cancel") == ATTO_DEPLOY_NO_CANDIDATE && atto.change("promote") == ATTO_DEPLOY_NO_CANDIDATE, "it is over");
    }
    {
        // The next process starts on the promoted version.
        Host h(file, 4, "", "Ledger", false);
        Endpoint atto(store); // it closes before the host
        h.deploy = atto.control;
        need(h.open("") == ATTO_SAVED_OK && std::string(atto_saved_error()).empty(), "it continues");
        need(atto_deploy_control_started_v1(atto.control) == ATTO_DEPLOY_OK && atto.ask("inspect") == 0 && atto.field("stable") == images.at("V2").second, atto.reply);
        need(h.tell(keys[0], "nine", "nine") == ATTO_SAVED_OK && h.run().empty(), "a message");
        is(file, keys[0], "start,one,two,six,seven,eight,nine, 6 0 v2", 0, renamed);
    }
    Host h(file, 4, "", "Ledger", false);
    need(h.open("") == ATTO_SAVED_ERROR && reason("history is gone"), "without the store it does not");
}
/// The new version may have the cure. Until the end the message waits, as it could fail there too.
void keys_that_stopped_go_on_after_a_promote() {
    for (const bool canary : {false, true}) {
        Host h(new_file(), 4, "", "Ledger", false);
        Endpoint atto;
        h.deploy = atto.control;
        need(h.open("") == ATTO_SAVED_OK && h.tell("k", "1", "one") == ATTO_SAVED_OK && h.tell("other", "1", "one") == ATTO_SAVED_OK && h.run().empty(), "a table");
        another_program_saves(h.file, "k", "x");
        need(h.tell("k", "2", "two") == ATTO_SAVED_OK && h.run() == std::set<std::string>{"k"}, "it stops on the old version");
        need(atto.stage("V2") == 0 && (canary ? atto.change("canary-start", "10000\t1,60000,0") : atto.change("traffic", "10000")) == 0, atto.reply);
        need(h.tell("other", "2", "two") == ATTO_SAVED_OK && h.run().empty() && atto_saved_key(h.table, "k") == ATTO_SAVED_STOPPED, "it waits while the new one is tried");
        need(canary ? atto.becomes("canary", "promoted") : atto.change("promote") == 0, atto.reply);
        need(h.run().empty() && atto_saved_key(h.table, "k") == ATTO_SAVED_OK, "it goes on with the new version");
        is(h.file, "k", "start,one,two, 2 0 v2", 0, renamed);
        need(atto.ask("inspect") == 0 && atto.field("stable_unhealthy") == "0", atto.reply);
    }
}
/// The process ends while some or all shards try a version, which only its own block can take back.
/// All of them: so it is between a promote and its record, too.
void a_deploy_that_was_cut_short() {
    const auto records = [](const std::string &store) {
        size_t count = 0;
        DIR *files = store.empty() ? nullptr : opendir(store.c_str());
        for (const dirent *file; files && (file = readdir(files));)
            count += std::string(file->d_name).find(".record") != std::string::npos;
        if (files)
            closedir(files);
        return count;
    };
    enum class Kept { nothing, half, all, no_image };
    for (const auto kept : {Kept::nothing, Kept::half, Kept::all, Kept::no_image}) {
        const bool recovers = kept == Kept::half || kept == Kept::all;
        const auto store = kept == Kept::nothing ? std::string() : socket_directory + "/cut" + std::to_string(int(kept)) + "-" + carriers;
        const uint32_t share = kept == Kept::all ? 4 : 2;
        const auto file = new_file();
        std::vector<std::string> keys;
        std::set<std::string> saved_by_it;
        const auto tell_all = [&](Host &h, const std::string &text) {
            for (const auto &key : keys)
                need(h.tell(key, text, text) == ATTO_SAVED_OK, "accepted");
            return h.run();
        };
        need(store.empty() || mkdir(store.c_str(), 0700) == 0, "a directory for the store");
        for (int i = 0; i < 12; ++i)
            keys.push_back("k" + std::to_string(i));
        {
            Host h(file, 4, "", "Ledger", false);
            Endpoint atto(store);
            h.deploy = atto.control;
            need(h.open("") == ATTO_SAVED_OK && tell_all(h, "one").empty() && atto.stage("V2") == 0 && atto.change("traffic", share == 4 ? "10000" : "5000") == 0, atto.reply);
            need(tell_all(h, "two").empty(), "both versions");
            for (const auto &key : keys)
                if (h.shard(key) < share)
                    saved_by_it.insert(key);
            need(!saved_by_it.empty() && (share == 4 || saved_by_it.size() < keys.size()), "keys on both");
        }
        need(records(store) == !store.empty(), "the store names the version that is tried");
        if (kept == Kept::no_image)
            need(unlink((store + "/" + images.at("V2").second + ".image").c_str()) == 0, "its image is lost");
        {
            Host h(file, 4, "", "Ledger", false);
            Endpoint atto(store);
            h.deploy = atto.control;
            need(h.open("") == ATTO_SAVED_OK, "it opens");
            if (recovers)
                need(std::string(atto_saved_error()).empty() && atto.ask("inspect") == 0 && atto.field("stable") == "host" && atto.field("candidate") == "none", "nothing is missing: " + atto.reply);
            else
                need(reason(std::to_string(saved_by_it.size()) + " keys were saved by a version that is not loaded") &&
                         reason("is not usable") == (kept == Kept::no_image), "it says what is missing");
            // One of them is converted by its message, and the others while nothing happens.
            const auto &first = *saved_by_it.begin();
            if (recovers) {
                need(h.tell(first, "three", "three") == ATTO_SAVED_OK && h.run().empty() && atto.becomes("images", "0"), "what it saved is converted");
                need(records(store) == 0, "the store forgets it");
                for (const auto &key : keys)
                    is(file, key, key == first ? "start,one,two,three, 3 1" : "start,one,two, 2 0", 0);
            }
            for (const auto &key : keys)
                need(h.tell(key, "three", "three") == (recovers && key == first ? ATTO_SAVED_DUPLICATE : ATTO_SAVED_OK), "accepted");
            std::set<std::string> stopped;
            for (std::set<std::string> more; !(more = h.run()).empty();)
                stopped.insert(more.begin(), more.end());
            need(stopped == (recovers ? std::set<std::string>() : saved_by_it), "only keys that it cannot read stop");
            need(atto.stage("Slow") == 0 && atto.change("abort") == 0 && atto.becomes("images", "0"), "another version can be tried meanwhile: " + atto.reply);
            if (!recovers) {
                need(atto.stage("V2") == 0 && h.run().empty(), "with that version they go on");
                need(atto.change("abort") == 0 && atto.becomes("images", "0"), "and no longer need it");
            }
            need(records(store) == 0, "nothing is left of it");
            for (const auto &key : keys)
                is(file, key, "start,one,two,three, 3 1", 0);
        }
        Host h(file, 4, "", "Ledger", false);
        need(h.open("") == ATTO_SAVED_OK, "the version before reads everything");
    }
}
void a_deploy_that_cannot_start_keys() {
    Host h(new_file(), 4, "", "Ledger", false);
    Endpoint atto;
    h.deploy = atto.control;
    need(h.open("") == ATTO_SAVED_OK, "a table");
    std::vector<std::string> keys; // of the first shard, then of the last
    for (const uint32_t shard : {0u, 0u, 3u})
        for (int i = 0;; ++i)
            if (const auto key = "n" + std::to_string(i); h.shard(key) == shard && std::find(keys.begin(), keys.end(), key) == keys.end()) {
                keys.push_back(key);
                break;
            }
    need(atto.stage("StartFails") == 0 && atto.change("canary-start", "2500,10000\t1,60000,0") == 0, atto.reply);
    need(h.tell(keys[0], "1", "one") == ATTO_SAVED_ERROR && reason("on_start failed") && atto.becomes("canary", "rolled-back"), "the canary sees it");
    need(h.tell(keys[0], "1", "one") == ATTO_SAVED_OK && h.run().empty() && atto.becomes("images", "0"), "the version before can");
    is(h.file, keys[0], "start,one, 1 1", 0);
    // One that waits for a minute, and with it every new key.
    need(atto.stage("SlowStart") == 0 && atto.change("canary-start", "2500,10000\t1,60000,0") == 0, atto.reply);
    std::vector<std::thread> tellers;
    std::atomic<int> told{0};
    for (const auto &key : {keys[1], keys[2]}) {
        tellers.emplace_back([&h, &told, key] { told += h.tell(key, "1", "one") == ATTO_SAVED_OK; });
        std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the first one has begun
    }
    need(told == 0 && atto.change("canary-cancel") == 0, atto.reply);
    for (auto &teller : tellers)
        teller.join();
    need(told == 2 && h.run().empty() && atto.becomes("images", "0"), "the version before starts both");
    is(h.file, keys[1], "start,one, 1 1", 0);
}
void arrays_and_enums() {
    const char *const shelf = "let level:enum Level{Low{},High{by:int;unit:enum Unit{Meter{},Foot{}};},Named{text:String;loud:bool;}};"
                              "let sizes:[int];let flags:[bool];let units:[enum Unit{Meter{},Foot{}}];"
                              "let rows:class $InvertedArray.Row{let $n:[int];let $even:[bool];let $unit:[enum Unit{Meter{},Foot{}}];};";
    const auto file = new_file();
    for (int round = 0; round < 3; ++round) {
        Host h(file, 2, round == 0 ? "ShelfV1" : round == 1 ? "ShelfMore" : "", "Shelf", round != 2);
        if (round == 2) {
            need(h.open("ShelfV1") == ATTO_SAVED_ERROR && reason("extra is gone"), "the version before");
            break;
        }
        const auto send = [&](AttoSavedKindV1 kind, int64_t number, const std::string &text) {
            const AttoSavedValueV1 value{kind, number, text.data(), text.size()};
            static int id = 0;
            need(atto_saved_tell(h.table, "s", std::to_string(++id).c_str(), &value) == ATTO_SAVED_OK && h.run().empty(), "a message of this type");
        };
        if (round == 0) {
            send(ATTO_SAVED_INT, 3, "");
            send(ATTO_SAVED_BOOL, 1, "");
            same(read(file, "s", shelf, "Shelf").state, "1 0 1 0 3 10 / 0 1 / 0 1 / 10 -1 0 1 1 1 / ", "two messages");
            // More than 1 MiB is not saved.
            const AttoSavedValueV1 many{ATTO_SAVED_STRING, 0, "many", 4};
            need(atto_saved_tell(h.table, "s", "many", &many) == ATTO_SAVED_OK && h.run().size() == 1 && atto_saved_key(h.table, "s") == ATTO_SAVED_STOPPED && reason("1 MiB"), "too much");
            need(atto_saved_resume(h.table, "s", 1) == ATTO_SAVED_OK && h.run().empty(), "without it");
        }
        send(ATTO_SAVED_STRING, 0, round ? "again" : "word");
        const auto more = std::string(shelf) + "let extra:int;";
        same(read(file, "s", round ? more.c_str() : shelf, "Shelf").state,
             round ? "2 0 0 again 3 10 20 30 / 0 1 0 0 / 0 1 0 0 / 20 -1 -2 -3 0 1 0 0 1 1 1 1 / 1 "
                   : "2 0 0 word 3 10 20 / 0 1 0 / 0 1 0 / 15 -1 -2 0 1 0 1 1 1 / ", "the arrays");
    }
}
/// As TextAndDoublesAreSavedAndCarriedAsync in atto-source.net, with the same actor and the same outputs.
void text_and_doubles() {
    const auto file = new_file();
    const auto outputs = [](const Host &h, const std::string &key) {
        std::vector<std::string> found;
        for (const auto &one : h.sent)
            if (one.substr(0, key.size() + 1) == key + " ")
                found.push_back(one.substr(one.find(' ', key.size() + 1) + 1));
        return found;
    };
    const auto all = [](const std::vector<std::string> &lines) {
        std::string text;
        for (const auto &line : lines)
            text += line + "\n";
        return text;
    };
    const auto more_than_fits = [](Host &h) {
        need(h.run() == std::set<std::string>{"full"} && atto_saved_key(h.table, "full") == ATTO_SAVED_STOPPED && reason("1 MiB"), "too much text");
        need(atto_saved_resume(h.table, "full", 1) == ATTO_SAVED_OK && h.run().empty(), "without it");
    };
    {
        Host h(file, 4, "NotesV1", "Notes");
        int id = 0;
        for (const auto *word : {"牛乳", "nan", "c"})
            need(h.tell("x", std::to_string(++id), word) == ATTO_SAVED_OK, word);
        need(h.tell("bits", "1", "é") == ATTO_SAVED_OK && h.tell("full", "1", "a") == ATTO_SAVED_OK && h.tell("full", "2", "many") == ATTO_SAVED_OK, "accepted");
        more_than_fits(h);
        same(all(outputs(h, "x")), all({"0.1 0.05,牛乳, 0.1 牛乳!?1.0+", "0.2 0.1,牛乳,,nan, 0.1 NaN 0.2 牛乳!??1.0- nan!2.0-",
                                        "0.30000000000000004 0.15000000000000002,牛乳,,nan,,c, 0.1 NaN 0.2 0.30000000000000004 牛乳!???1.0+ c!3.0000000000000004-"}), "the first version");
    }
    {
        Store store(file);
        Store::Transaction reading(store);
        std::string found;
        for (const auto byte : store.activate({"tenant", "test", "Notes", "bits"}).saved.state)
            for (const int half : {byte >> 4, byte & 15})
                found.push_back("0123456789ABCDEF"[half]);
        same(found, notes_state, "the bytes that .NET saves");
    }
    Host h(file, 4, "NotesMore", "Notes");
    need(h.tell("x", "4", "d") == ATTO_SAVED_OK && h.tell("full", "3", "b") == ATTO_SAVED_OK && h.run().empty(), "the next version");
    same(all(outputs(h, "x")), all({"0.4 0.2,牛乳,,nan,,c,,d, 0.1 NaN 0.2 0.30000000000000004 0.4 牛乳!????1.0- d!4.0-"}), "carried");
    same(all(outputs(h, "full")), all({"0.2 0.1,a,,b, 0.1 0.2 a!??1.0- b!2.0-"}), "without the message that was too large");
    // A block gives the arrays other names, and another one gives them back.
    h.sent.clear();
    need(h.move_all(h.load("NotesMoved"), 1) == ATTO_SAVED_OK && h.tell("x", "5", "e") == ATTO_SAVED_OK && h.run().empty(), "a version with a block");
    need(h.move_all(h.load("NotesMore"), 2) == ATTO_SAVED_OK && h.tell("x", "6", "f") == ATTO_SAVED_OK && h.run().empty(), "and back");
    same(all(outputs(h, "x")), all({"0.5 0.25,牛乳,,nan,,c,,d,,e, 0.1 NaN 0.2 0.30000000000000004 0.4 0.5 牛乳!?????1.0+ e!5.0-",
                                    "0.6 0.3,牛乳,,nan,,c,,d,,e,,f, 0.1 NaN 0.2 0.30000000000000004 0.4 0.5 0.6 牛乳!??????1.0- f!6.0-"}), "moved by a block");
}
void what_is_refused() {
    Host h(new_file(), 64);
    const AttoSavedValueV1 number{ATTO_SAVED_INT, 1, nullptr, 0}, none{};
    need(atto_saved_tell(h.table, "a", "1", &number) == ATTO_SAVED_ERROR && reason("does not receive"), "an int");
    need(atto_saved_tell(h.table, "a", "1", &none) == ATTO_SAVED_ERROR && reason("invalid argument"), "nothing");
    for (const auto *key : {"", "  ", "a\n", "\xc3\xa4"})
        need(h.tell(key, "1", "one") == ATTO_SAVED_ERROR && reason("ASCII"), "this key");
    need(h.tell("a", "", "one") == ATTO_SAVED_ERROR && h.tell("a", "1", "\xff") == ATTO_SAVED_ERROR && reason("UTF-8"), "this text");
    need(atto_saved_start(h.table, 64) == ATTO_SAVED_ERROR && reason("no shard"), "a shard that does not exist");
    uint64_t version = 0, epoch = 1;
    need(atto_saved_load(h.host, images.at("V2").first.c_str(), images.at("More").second.c_str(), &version) == ATTO_SAVED_ERROR, "another digest");
    need(atto_saved_move(h.table, 0, 9, &epoch) == ATTO_SAVED_ERROR && reason("no version 9"), "an unknown version");
    Host other(h.file, 4, "", "Nobody", false);
    need(other.open("") == ATTO_SAVED_ERROR && reason("no actor Nobody"), "an unknown actor");
    for (const auto *version : {"Boxed", "Maybe"}) {
        Host holds(new_file(), 4, version, "Ledger", false);
        need(holds.open(version) == ATTO_SAVED_ERROR && reason("cannot be saved"), version);
    }
    // The digits of this address are those of tests in Java and .NET.
    AttoSavedTableV1 *counters = nullptr;
    const AttoSavedTableOptionsV1 options{h.file.c_str(), "tenant", "shards", "Counter", h.load("Counter"), 64, nullptr, nullptr, nullptr, nullptr, 0, nullptr, 0};
    uint32_t shard = 0;
    need(atto_saved_table_open(h.host, &options, &counters) == ATTO_SAVED_OK && atto_saved_shard(counters, "key-0", &shard) == ATTO_SAVED_OK && shard == 37, "key-0 is in shard 37 of 64");
    Host fails(new_file(), 1, "StartFails");
    need(fails.tell("a", "1", "one") == ATTO_SAVED_ERROR && reason("on_start failed"), "a first state that cannot be made");
    need(fails.run().empty() && !Store(fails.file).exists({"tenant", "test", "Ledger", "a"}), "nothing was stored");
}
/// Tells messages and runs them until it is killed. It says which were accepted.
void crash(const std::string &file) {
    Host h(file);
    for (int i = 0; i < 5; ++i)
        (void)atto_saved_resume(h.table, ("k" + std::to_string(i)).c_str(), 0);
    for (int n = 0;; ++n) {
        const auto key = "k" + std::to_string(n % 5);
        std::printf("?%s %d\n", key.c_str(), n / 5); // it may be accepted now
        std::fflush(stdout);
        const auto status = h.tell(key, std::to_string(n / 5), std::to_string(n / 5));
        need(status == ATTO_SAVED_OK || status == ATTO_SAVED_DUPLICATE, "accepted");
        std::printf("%s %d\n", key.c_str(), n / 5);
        std::fflush(stdout);
        if (n % 3 == 0)
            need(h.run().empty(), "nothing stops");
    }
}
/// After a crash: every message ran once and in order.
void after_crashes(const std::string &file) {
    Host h(file);
    for (int i = 0; i < 5; ++i)
        (void)atto_saved_resume(h.table, ("k" + std::to_string(i)).c_str(), 0);
    need(h.run().empty(), "nothing stops");
    for (int i = 0; i < 5; ++i) {
        const auto key = "k" + std::to_string(i);
        if (!Store(file).exists({"tenant", "test", "Ledger", key})) { // none was accepted before the power was cut
            std::printf("%s 0\n", key.c_str());
            continue;
        }
        const auto count = read(file, key).version;
        std::string log = "start,";
        for (int64_t n = 0; n < count; ++n)
            log += std::to_string(n) + ",";
        is(file, key, log + " " + std::to_string(count) + " " + std::to_string(count % 2), 0);
        std::printf("%s %lld\n", key.c_str(), static_cast<long long>(count));
    }
}
/// The same for an actor that keeps arrays, while its shards change between two versions
/// whose blocks give the arrays other names. Keys are converted by their next message.
void crash_arrays(const std::string &file) {
    Host h(file, 4, "NotesMoved", "Notes");
    const uint64_t versions[] = {h.load("NotesMore"), h.load("NotesMoved")};
    uint64_t epochs[4] = {1, 1, 1, 1};
    for (int i = 0; i < 5; ++i)
        (void)atto_saved_resume(h.table, ("k" + std::to_string(i)).c_str(), 0);
    for (int n = 0;; ++n) {
        const auto key = "k" + std::to_string(n % 5);
        std::printf("?%s %d\n", key.c_str(), n / 5); // it may be accepted now
        std::fflush(stdout);
        const auto status = h.tell(key, std::to_string(n / 5), std::to_string(n / 5));
        need(status == ATTO_SAVED_OK || status == ATTO_SAVED_DUPLICATE, "accepted");
        std::printf("%s %d\n", key.c_str(), n / 5);
        std::fflush(stdout);
        if (n % 3 == 0)
            need(h.run().empty(), "nothing stops");
        if (n % 7 == 0) { // so messages also wait for the other version
            auto &epoch = epochs[n / 7 % 4];
            need(atto_saved_move(h.table, n / 7 % 4, versions[(epoch + 1) % 2], &epoch) == ATTO_SAVED_OK, "the other version");
        }
    }
}
/// Every array then holds what it holds without crashes and other versions.
void after_array_crashes(const std::string &file) {
    const auto last = [](Host &h, const std::string &key) {
        h.sent.clear();
        need(h.tell(key, "end", "end") == ATTO_SAVED_OK && h.run().empty() && !h.sent.empty(), "the last message of " + key);
        const auto &line = h.sent.back(); // the key, a number for the output, and all that the actor keeps
        return line.substr(line.find(' ', key.size() + 1) + 1);
    };
    Host h(file, 4, "NotesMoved", "Notes"), plain(file + "-plain", 4, "NotesV1", "Notes");
    for (int i = 0; i < 5; ++i)
        (void)atto_saved_resume(h.table, ("k" + std::to_string(i)).c_str(), 0);
    need(h.run().empty(), "nothing stops");
    for (int i = 0; i < 5; ++i) {
        const auto key = "k" + std::to_string(i), found = last(h, key);
        int count = 0;
        for (; found.find("," + std::to_string(count) + ",,") != std::string::npos; ++count)
            need(plain.tell(key, std::to_string(count), std::to_string(count)) == ATTO_SAVED_OK, "accepted");
        same(found, last(plain, key), "the arrays of " + key);
        std::printf("%s %d\n", key.c_str(), count);
    }
}
/// One of several processes on a file. It tells and runs messages until it is killed, and
/// says which it tries ("?key text") and which were accepted ("!key text"). The test of
/// atto-source.net, `--shared-with`, can start it beside its own processes, too.
void share(const char *name, const std::string &file) {
    Sharer h(file, name, 500, 8);
    for (int n = 0;; ++n) {
        const auto key = "k" + std::to_string(n % 5), text = std::string(name) + "." + std::to_string(n);
        std::printf("?%s %s\n", key.c_str(), text.c_str());
        std::fflush(stdout);
        need(h.tell(key, text, text) == ATTO_SAVED_OK, "accepted");
        std::printf("!%s %s\n", key.c_str(), text.c_str());
        std::fflush(stdout);
        h.turn();
    }
}
/// After them: runs the rest, and says what ran.
void ran(const std::string &file) {
    Sharer h(file, "last", 500, 8);
    std::set<std::string> left;
    for (int i = 0; i < 5; ++i)
        left.insert("k" + std::to_string(i));
    until([&] {
        for (auto key = left.begin(); key != left.end();)
            key = read(file, *key).waiting ? std::next(key) : left.erase(key);
        return left.empty();
    }, "the rest runs", {&h});
    for (int i = 0; i < 5; ++i) {
        const auto state = read(file, "k" + std::to_string(i)).state;
        std::printf("k%d %s\n", i, state.substr(0, state.find(' ')).c_str());
    }
}
} // namespace
int main(int argc, char **argv) {
    const std::string first = argc > 2 ? argv[1] : "";
    if (first == "crash" || first == "check") {
        (first == "crash" ? crash : after_crashes)(argv[2]);
        return 0;
    }
    if (first == "share" && argc == 4) {
        share(argv[2], argv[3]);
        return 0;
    }
    if (first == "ran") {
        ran(argv[2]);
        return 0;
    }
    const bool arrays = first == "crash-arrays" || first == "check-arrays";
    if (!arrays) {
        directory = first;
        carriers = argv[2];
    }
    for (int i = 3; i < argc; ++i) {
        const std::string text = argv[i];
        const auto name = text.find('='), digest = text.rfind(':');
        images[text.substr(0, name)] = {text.substr(name + 1, digest - name - 1), text.substr(digest + 1)};
    }
    if (arrays) {
        (first == "crash-arrays" ? crash_arrays : after_array_crashes)(argv[2]);
        return 0;
    }
    char short_name[] = "/tmp/atto-saved-XXXXXX";
    need(mkdtemp(short_name), "a directory for sockets");
    socket_directory = short_name;
    one_key_outlives_its_host();
    a_failure_stops_one_key();
    waiting_holds_no_thread();
    closing_drops_what_runs();
    many_keys_and_threads();
    versions_take_over();
    a_later_version_opens_the_file();
    a_state_type_that_is_not_loaded();
    outputs_of_another_program_arrive();
    outputs_go_to_the_sink();
    the_report_shows_what_waits();
    old_receipts_are_removed();
    processes_share_the_shards();
    deploys_change_the_version();
    keys_that_stopped_go_on_after_a_promote();
    a_deploy_that_was_cut_short();
    a_deploy_that_cannot_start_keys();
    arrays_and_enums();
    text_and_doubles();
    what_is_refused();
    std::filesystem::remove_all(socket_directory);
    std::printf("PASS saved actor host: %d checks\n", checks.load());
}
