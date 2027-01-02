// Calls of the C interface in an unusual order, and from several threads.
//   order DATABASE          the library was built without a journal on several computers
//   order DATABASE nodes    it was built with event_sourced_nodes_fixture.hpp, and opens that
#include "EventSourcedHostV1.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

extern "C" const char atto_event_sourced_program_v1[];
extern "C" void atto_event_sourced_test_fail(std::int32_t count, std::int32_t hide);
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
    atto_event_sourced_store_close_v1(store);
    std::puts("ok");
}
