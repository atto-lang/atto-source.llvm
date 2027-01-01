// Runs bank accounts on the actor runtime for event_sourced_service_v1.test.mjs, and for
// the tests in capi/ of atto-eventlog.rs, where DATABASE is a directory with journal.conf.
//   host check DIRECTORY          runs all checks and prints one line for each
//   host run DATABASE ACTORS      moves money in every account until it is killed, and prints
//                                 "open|ack|lost ACCOUNT COMMANDS BALANCE"
//   host settle DATABASE ACTORS   only sends the effects that are left, and then ends
#include "EventSourcedServiceV1.hpp"

#ifdef ATTO_TEST_STORAGE
// A journal on other computers. TestStorage takes the same arguments as Store, and its
// owners have a lease.
#include ATTO_TEST_STORAGE
static constexpr bool LEASES = true;
#else
using TestStorage = atto::event_sourced_v1::Store;
static constexpr bool LEASES = false;
#endif

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <thread>

using namespace atto::event_sourced_v1;
extern "C" const Program atto_event_sourced_program_v1;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::abort(); } } while (0)

static Bytes open_account(const std::string& owner) { Bytes out; put32(out, 1); put_prefixed(out, owner); return out; }
static Bytes amount(std::uint32_t which, std::int64_t cents) { Bytes out; put32(out, which); put64(out, static_cast<std::uint64_t>(cents)); return out; }
static Bytes deposit(std::int64_t cents) { return amount(2, cents); }
static Bytes withdraw(std::int64_t cents) { return amount(3, cents); }
/// The balance is the first field of the stored state.
static std::int64_t balance(const Bytes& state) {
    std::uint64_t out = 0;
    for (std::size_t i = 0; i < 8; ++i) out = out << 8 | state.at(i);
    return static_cast<std::int64_t>(out);
}

/// Holds the disk just before a command with this operation ID is written.
struct Gate {
    std::mutex lock;
    std::condition_variable changed;
    std::string hold;
    bool held = false;
    std::thread::id storage;

    void probe(const char* when, const std::string& operation) {
        std::unique_lock<std::mutex> guard(lock);
        storage = std::this_thread::get_id();
        if (operation != hold || std::string(when) != "before-append") return;
        held = true;
        changed.notify_all();
        changed.wait(guard, [&] { return hold.empty(); });
        held = false;
    }
    void close(const std::string& operation) { std::lock_guard<std::mutex> guard(lock); hold = operation; }
    void wait_held() { std::unique_lock<std::mutex> guard(lock); changed.wait(guard, [&] { return held; }); }
    void release() { std::lock_guard<std::mutex> guard(lock); hold.clear(); changed.notify_all(); }
};

/// One reply or start that the main thread waits for.
template <class T> struct Waiting {
    std::mutex lock;
    std::condition_variable changed;
    std::vector<T> got;
    void put(T value) { std::lock_guard<std::mutex> guard(lock); got.push_back(std::move(value)); changed.notify_all(); }
    std::size_t count() { std::lock_guard<std::mutex> guard(lock); return got.size(); }
    const std::vector<T>& wait(std::size_t n) { std::unique_lock<std::mutex> guard(lock); changed.wait(guard, [&] { return got.size() >= n; }); return got; }
};
struct Replies : Waiting<Reply> {
    Service::OnReply callback() { return [this](Reply reply) { put(std::move(reply)); }; }
};
struct Opens : Waiting<Opened> {
    Service::OnOpen callback() { return [this](const Opened& opened) { put(opened); }; }
};

/// A VM with one thread for actors and one for each store. Each extra slot in the actor
/// pool is an ordinary actor that counts its messages.
struct Host {
    static constexpr std::size_t QUEUE = 32;
    Gate gate;
    std::vector<std::unique_ptr<Storage>> stores;
    std::size_t lanes;
    Service service;
    OresNativeVM* vm = nullptr;
    OresNativeActorRef plain{};
    std::atomic<int> pings{0};
    Waiting<std::pair<ActorId, Effect>> effects;
    std::thread::id actors;
    std::atomic<bool> done{false};
    std::thread ticker;

    Host(const std::string& file, std::size_t count, std::size_t storage_queue = 0, Service::OnEffect on_effect = {})
        : Host(one(std::make_unique<TestStorage>(file, "tenant-a")), count, storage_queue, std::move(on_effect)) {}
    Host(std::vector<std::unique_ptr<Storage>> all, std::size_t count, std::size_t storage_queue = 0, Service::OnEffect on_effect = {})
        : stores(std::move(all)), lanes(count),
          service(pointers(stores), place(count), on_effect ? on_effect : [this](ActorId id, const Effect& effect) { effects.put({id, effect}); }, [this](const char* when, const std::string& operation) { gate.probe(when, operation); }) {
        OresNativeVMConfig config{};
        OresNativeVMWakeConfig wakes{};
        for (auto& domain : config.domains) {
            domain = {1, 1, 1, [](void*, std::size_t, std::uint64_t) { std::abort(); }, nullptr, nullptr, this};
        }
        config.domains[ORES_NATIVE_VM_SHARED] = {count + 1, QUEUE, 1, [](void* self, std::size_t slot, std::uint64_t payload) {
            static_cast<Host*>(self)->message(slot, payload);
        }, nullptr, nullptr, this};
        config.domains[ORES_NATIVE_VM_TRUSTED_PRIVATE] = {stores.size(), storage_queue ? storage_queue : count + 2, stores.size(), [](void* self, std::size_t slot, std::uint64_t payload) {
            static_cast<Host*>(self)->service.on_storage(slot, payload);
        }, nullptr, nullptr, this};
        wakes.domains[ORES_NATIVE_VM_SHARED] = [](void* self, std::size_t slot, OresNativeWakeTicket ticket, OresNativeWakeOutcome outcome) {
            static_cast<Host*>(self)->service.on_wake(slot, ticket, outcome);
        };
        vm = ores_native_vm_open_with_wakes(&config, &wakes);
        CHECK(vm);
        CHECK(ores_native_vm_configure_retained_cleanup(vm, ORES_NATIVE_VM_SHARED, [](void* self, std::size_t slot, OresNativeRetainedDataTicket) {
            return static_cast<Host*>(self)->service.on_cleanup(slot);
        }));
        try { service.start(vm); } catch (...) {
            ores_native_vm_retire(vm);
            CHECK(ores_native_vm_close(vm));
            throw;
        }
        plain = ores_native_vm_spawn(vm, ORES_NATIVE_VM_SHARED, count);
        ticker = std::thread([this] {
            while (!done) {
                service.renew();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        });
    }
    ~Host() {
        service.shutdown();
        done = true;
        ticker.join();
        CHECK(ores_native_vm_stop(vm, ORES_NATIVE_VM_SHARED, plain));
        ores_native_vm_retire(vm);
        CHECK(ores_native_vm_close(vm));
    }
    static std::vector<std::unique_ptr<Storage>> one(std::unique_ptr<Storage> store) {
        std::vector<std::unique_ptr<Storage>> out;
        out.push_back(std::move(store));
        return out;
    }
    static std::vector<Storage*> pointers(const std::vector<std::unique_ptr<Storage>>& all) {
        std::vector<Storage*> out;
        for (const auto& store : all) out.push_back(store.get());
        return out;
    }
    static Service::Place place(std::size_t count) {
        Service::Place out;
        out.lanes = count;
        return out;
    }
    void message(std::size_t slot, std::uint64_t payload) {
        if (service.owns_lane(slot)) return service.on_message(slot, payload);
        actors = std::this_thread::get_id();
        ++pings;
    }
    ActorId open(const std::string& key, Opens& opens) {
        ActorId id;
        CHECK(service.open(atto_event_sourced_program_v1, key, opens.callback(), id) == Admission::Accepted);
        return id;
    }
    /// Opens an account and waits until it is ready.
    ActorId ready(const std::string& key, Opened* result = nullptr) {
        Opens opens;
        const ActorId id = open(key, opens);
        const Opened opened = opens.wait(1)[0];
        CHECK(opened.error.empty());
        if (result) *result = opened;
        return id;
    }
    void submit(ActorId id, const std::string& operation, Bytes command, Replies& replies) {
        CHECK(service.submit(id, operation, std::move(command), replies.callback()) == Admission::Accepted);
    }
    Reply ask(ActorId id, const std::string& operation, Bytes command) {
        Replies replies;
        submit(id, operation, std::move(command), replies);
        return replies.wait(1)[0];
    }
};

static bool is(const Reply& reply, Status status, std::int64_t version, bool duplicate = false) {
    return reply.status == status && reply.version == version && reply.duplicate == duplicate;
}

// The event type is stored with the first command, so that one ends at version 2.

static void other_actors_run(const std::string& file) {
    Host host(file, 2);
    const ActorId ada = host.ready("ada"), bob = host.ready("bob");
    CHECK(is(host.ask(ada, "open", open_account("Ada")), Status::Committed, 2));
    host.gate.close("slow");
    Replies slow, queued;
    host.submit(ada, "slow", deposit(5), slow);
    host.gate.wait_held();
    host.submit(bob, "open", open_account("Bob"), queued);
    // The only actor thread is free while the disk is busy.
    for (int i = 0; i < 1000;) {
        if (ores_native_vm_try_send(host.vm, ORES_NATIVE_VM_SHARED, host.plain, 1) == ORES_NATIVE_SEND_ACCEPTED) ++i;
        else std::this_thread::yield();
    }
    while (host.pings < 1000) std::this_thread::yield();
    CHECK(slow.count() == 0 && queued.count() == 0);
    host.gate.release();
    CHECK(is(slow.wait(1)[0], Status::Committed, 3) && is(queued.wait(1)[0], Status::Committed, 2));
    CHECK(host.actors != host.gate.storage);
    CHECK(ores_native_vm_started_carriers(host.vm, ORES_NATIVE_VM_SHARED) == 1);
    CHECK(ores_native_vm_started_carriers(host.vm, ORES_NATIVE_VM_TRUSTED_PRIVATE) == 1);
    CHECK(ores_native_vm_started_carriers(host.vm, ORES_NATIVE_VM_MAIN) == 0);
}

static void one_at_a_time(const std::string& file) {
    Host host(file, 1);
    const ActorId id = host.ready("ada");
    host.gate.close("open");
    Replies first, rest;
    host.submit(id, "open", open_account("Ada"), first);
    host.gate.wait_held();
    // The waiting command keeps its place in the queue.
    std::size_t accepted = 0;
    while (host.service.submit(id, "d" + std::to_string(accepted), deposit(1), rest.callback()) == Admission::Accepted) ++accepted;
    CHECK(accepted == Host::QUEUE - 1);
    host.gate.release();
    const auto& replies = rest.wait(accepted);
    for (std::size_t i = 0; i < accepted; ++i) {
        const auto n = static_cast<std::int64_t>(i);
        CHECK(is(replies[i], Status::Committed, n + 3) && balance(*replies[i].state) == n + 1);
    }
    CHECK(is(host.ask(id, "d0", deposit(1)), Status::Committed, 3, true));
    CHECK(host.ask(id, "d0", deposit(2)).status == Status::Conflict);
    for (const bool duplicate : {false, true}) {
        const Reply refused = host.ask(id, "w", withdraw(1000));
        CHECK(refused.status == Status::Refused && refused.detail == "not enough money" && refused.duplicate == duplicate);
    }
    CHECK(host.ask(id, "bad", Bytes{9}).status == Status::Fault);
    CHECK(rest.count() == accepted);
}

static void lanes_are_used_again(const std::string& file) {
    Host host(file, 1);
    const ActorId old = host.ready("ada");
    CHECK(is(host.ask(old, "open", open_account("Ada")), Status::Committed, 2));
    ActorId none;
    CHECK(host.service.open(atto_event_sourced_program_v1, "bob", {}, none) == Admission::Full);
    Replies last;
    Waiting<int> closed;
    host.submit(old, "d", deposit(7), last);
    CHECK(host.service.close(old, [&] { closed.put(1); }) == Admission::Accepted);
    closed.wait(1);
    CHECK(is(last.wait(1)[0], Status::Committed, 3));
    const ActorId bob = host.ready("bob");
    CHECK(bob.lane == old.lane);
    const Reply late = host.ask(old, "late", deposit(1));
    CHECK(late.status == Status::Unavailable && late.detail == "CLOSED");
    // A second close of the old actor must not free the lane of the new one.
    closed.got.clear();
    CHECK(host.service.close(old, [&] { closed.put(1); }) == Admission::Accepted);
    closed.wait(1);
    CHECK(host.service.open(atto_event_sourced_program_v1, "ada", {}, none) == Admission::Full);
    CHECK(is(host.ask(bob, "open", open_account("Bob")), Status::Committed, 2));
    closed.got.clear();
    CHECK(host.service.close(bob, [&] { closed.put(1); }) == Admission::Accepted);
    closed.wait(1);
    Opened again;
    host.ready("ada", &again);
    CHECK(again.version == 3 && balance(again.state) == 7);
}

static void only_the_newest_owner_writes(const std::string& file) {
    Host host(file, 2);
    const ActorId old = host.ready("ada");
    CHECK(is(host.ask(old, "open", open_account("Ada")), Status::Committed, 2));
    const ActorId now = host.ready("ada");
    CHECK(host.ask(old, "d", deposit(1)).status == Status::Stale);
    CHECK(host.ask(old, "e", deposit(1)).status == Status::Unavailable);
    CHECK(is(host.ask(now, "d", deposit(1)), Status::Committed, 3));
}

static void effects_are_sent_until_confirmed(const std::string& file) {
    Host host(file, 2);
    const ActorId old = host.ready("ada");
    Replies replies;
    host.submit(old, "open", open_account("Ada"), replies);
    host.submit(old, "in", deposit(10), replies);
    host.submit(old, "out-1", withdraw(3), replies);
    host.submit(old, "out-2", withdraw(4), replies);
    const auto sent = host.effects.wait(2);
    CHECK(replies.count() == 4);
    CHECK(sent[0].first.lane == old.lane && sent[0].second.operation == "out-1" && sent[1].second.operation == "out-2");
    Replies confirmed;
    CHECK(host.service.confirm(old, sent[0].second, confirmed.callback()) == Admission::Accepted);
    CHECK(confirmed.wait(1)[0].status == Status::Committed);
    // The next owner sends the other one again, with the same ID.
    const ActorId now = host.ready("ada");
    const auto again = host.effects.wait(3);
    CHECK(again[2].first.lane == now.lane && again[2].second.id == sent[1].second.id && again[2].second.value == sent[1].second.value);
    CHECK(host.service.confirm(old, sent[1].second, confirmed.callback()) == Admission::Accepted);
    CHECK(confirmed.wait(2)[1].status == Status::Stale);
    CHECK(host.service.confirm(now, sent[1].second, confirmed.callback()) == Admission::Accepted);
    CHECK(confirmed.wait(3)[2].status == Status::Committed);
    Waiting<int> closed;
    CHECK(host.service.close(old, [&] { closed.put(1); }) == Admission::Accepted);
    closed.wait(1);
    host.ready("ada");
    CHECK(host.effects.count() == 3);
}

static void stopped_while_writing(const std::string& file) {
    Host host(file, 2);
    const ActorId id = host.ready("ada");
    CHECK(is(host.ask(id, "open", open_account("Ada")), Status::Committed, 2));
    host.gate.close("d");
    Replies writing, queued;
    host.submit(id, "d", deposit(3), writing);
    host.gate.wait_held();
    host.submit(id, "e", deposit(4), queued);
    OresNativeActorScheduler* scheduler = ores_native_vm_host_scheduler(host.vm, ORES_NATIVE_VM_SHARED);
    // Generation 1 of the first slot that the service uses.
    const OresNativeActorRef lane{host.plain.scheduler_domain, id.lane, 1};
    CHECK(ores_native_actor_scheduler_stop(scheduler, lane));
    // The callers hear it now. The lane is done only when the disk is.
    CHECK(writing.wait(1)[0].status == Status::OutcomeUnknown);
    CHECK(queued.wait(1)[0].status == Status::Unavailable);
    CHECK(!ores_native_actor_scheduler_poll_done(scheduler, lane));
    host.gate.release();
    while (!ores_native_actor_scheduler_poll_done(scheduler, lane)) std::this_thread::yield();
    CHECK(host.service.submit(id, "f", deposit(1), {}) == Admission::Closed);
    Opened again;
    const ActorId next = host.ready("ada", &again);
    CHECK(again.version == 3 && balance(again.state) == 3);
    CHECK(is(host.ask(next, "d", deposit(3)), Status::Committed, 3, true));
    CHECK(is(host.ask(next, "e", deposit(4)), Status::Committed, 4));
}

static void small_storage_queue_is_refused(const std::string& file) {
    bool refused = false;
    try { Host host(file, 4, 5); } catch (const Error& error) { refused = std::string(error.what()) == "INVALID_SERVICE"; }
    CHECK(refused);
}

static void shutdown_finishes_the_queue(const std::string& file) {
    Opens opens;
    Replies replies;
    {
        Host host(file, 4);
        for (const char* name : {"a", "b", "c", "d"}) {
            const ActorId id = host.open(name, opens);
            host.submit(id, "open", open_account(name), replies);
            for (int i = 0; i < 20; ++i) host.submit(id, "d" + std::to_string(i), deposit(1), replies);
        }
        host.service.shutdown();
        CHECK(replies.count() == 4 * 21);
        CHECK(host.service.submit(ActorId{0, 1}, "late", deposit(1), {}) == Admission::Closed);
    }
    for (const Reply& reply : replies.got) CHECK(reply.status == Status::Committed);
}

/// A journal that gives HELD while another owner has the actor, like one on other
/// computers. The leases are shared by all stores in this process and never end, so each
/// check uses other names.
struct Leased : Store {
    static inline std::mutex lock;
    static inline std::map<Bytes, std::int64_t> owners;
    static inline std::atomic<int> tries{0}, renewed{0};
    using Store::Store;
    Taken take(const Bytes& stream) override {
        std::lock_guard<std::mutex> guard(lock);
        ++tries;
        if (owners.count(stream)) fail("HELD");
        Taken out = Store::take(stream);
        owners[stream] = out.epoch;
        return out;
    }
    void renew() override { ++renewed; }
    void release(const Bytes& stream, std::int64_t epoch) override {
        std::lock_guard<std::mutex> guard(lock);
        if (const auto at = owners.find(stream); at != owners.end() && at->second == epoch) owners.erase(at);
    }
    static std::size_t count() { std::lock_guard<std::mutex> guard(lock); return owners.size(); }
};

static void waits_for_the_last_owner(const std::string& path) {
    const std::string file = path + "-local";
    Waiting<int> closed;
    Host first(Host::one(std::make_unique<Leased>(file, "tenant-a")), 2);
    Host second(Host::one(std::make_unique<Leased>(file, "tenant-a")), 2);
    const ActorId old = first.ready("ada");
    CHECK(is(first.ask(old, "open", open_account("Ada")), Status::Committed, 2));
    Opens opens;
    Replies replies;
    const ActorId now = second.open("ada", opens);
    second.submit(now, "d", deposit(5), replies);
    // It tries again and again, and another actor on the same store can work.
    const int before = Leased::tries, renewed = Leased::renewed;
    const ActorId bob = second.ready("bob");
    CHECK(is(second.ask(bob, "open", open_account("Bob")), Status::Committed, 2));
    while (Leased::tries < before + 3 || Leased::renewed < renewed + 3) std::this_thread::yield();
    CHECK(opens.count() == 0 && replies.count() == 0);
    CHECK(is(first.ask(old, "c", deposit(1)), Status::Committed, 3));
    CHECK(first.service.close(old, [&] { closed.put(1); }) == Admission::Accepted);
    closed.wait(1);
    CHECK(opens.wait(1)[0].version == 3);
    CHECK(is(replies.wait(1)[0], Status::Committed, 4) && balance(*replies.got[0].state) == 6);

    // A shutdown does not wait for the other owner.
    Opens never;
    Replies none;
    const ActorId waiting = first.open("bob", never);
    first.submit(waiting, "d", deposit(5), none);
    first.service.shutdown();
    CHECK(never.wait(1)[0].error == "HELD" && none.wait(1)[0].status == Status::Unavailable);

    // An actor that the runtime stopped does not keep the next owner out.
    second.gate.close("stuck");
    Replies stuck;
    second.submit(bob, "stuck", deposit(3), stuck);
    second.gate.wait_held();
    CHECK(ores_native_actor_scheduler_stop(ores_native_vm_host_scheduler(second.vm, ORES_NATIVE_VM_SHARED), {second.plain.scheduler_domain, bob.lane, 1}));
    CHECK(stuck.wait(1)[0].status == Status::OutcomeUnknown);
    CHECK(Leased::count() == 2);
    second.gate.release();
    while (Leased::count() != 1) std::this_thread::yield();
}

/// A store that fails to read the events, after it has taken the actor.
struct Unreadable : Leased {
    using Leased::Leased;
    Page read(const Bytes&, std::int64_t, std::int64_t) override { fail("SQLITE_FAILURE"); }
};

static void a_failed_start_is_released(const std::string& path) {
    const std::string file = path + "-local";
    const std::size_t before = Leased::count();
    Waiting<int> closed;
    Host host(Host::one(std::make_unique<Unreadable>(file, "tenant-a")), 1);
    Opens opens;
    const ActorId id = host.open("carol", opens);
    CHECK(opens.wait(1)[0].error == "SQLITE_FAILURE" && Leased::count() == before + 1);
    CHECK(host.ask(id, "open", open_account("Carol")).detail == "SQLITE_FAILURE");
    CHECK(host.service.close(id, [&] { closed.put(1); }) == Admission::Accepted);
    closed.wait(1);
    CHECK(Leased::count() == before);
}

static void several_stores_work_at_the_same_time(const std::string& file) {
    std::vector<std::unique_ptr<Storage>> stores;
    for (int i = 0; i < 2; ++i) stores.push_back(std::make_unique<TestStorage>(file, "tenant-a"));
    Host host(std::move(stores), 3);
    const ActorId a = host.ready("a"), b = host.ready("b"), c = host.ready("c");
    CHECK(is(host.ask(a, "open", open_account("A")), Status::Committed, 2));
    host.gate.close("slow");
    Replies slow, same;
    host.submit(a, "slow", deposit(1), slow);
    host.gate.wait_held();
    // The third lane shares the store of the first one, and the second does not.
    host.submit(c, "open", open_account("C"), same);
    CHECK(is(host.ask(b, "open", open_account("B")), Status::Committed, 2));
    CHECK(slow.count() == 0 && same.count() == 0);
    host.gate.release();
    CHECK(is(slow.wait(1)[0], Status::Committed, 3) && is(same.wait(1)[0], Status::Committed, 2));

    stores.clear();
    stores.push_back(std::make_unique<Store>(file + "-local", "tenant-a"));
    stores.push_back(std::make_unique<Store>(file + "-local", "tenant-b"));
    bool refused = false;
    try { Host other(std::move(stores), 2); } catch (const Error& error) { refused = std::string(error.what()) == "INVALID_SERVICE"; }
    CHECK(refused);
}

/// Sends each effect to one actor, which adds up what the accounts withdraw. Effects
/// wait here, because that actor's queue is short.
struct Collector {
    Host* host = nullptr;
    ActorId id;
    std::mutex lock;
    std::condition_variable idle;
    std::deque<std::pair<ActorId, Effect>> waiting;
    bool lost = false;

    void add(ActorId from, const Effect& effect) {
        std::lock_guard<std::mutex> guard(lock);
        waiting.emplace_back(from, effect);
        if (waiting.size() == 1) send();
    }
    void wait() { std::unique_lock<std::mutex> guard(lock); idle.wait(guard, [&] { return waiting.empty(); }); }

private:
    /// Needs the lock.
    void send() {
        const Effect& effect = waiting.front().second;
        std::uint64_t amount = 0;  // The first field.
        for (std::size_t i = 0; i < 8; ++i) amount = amount << 8 | effect.value.at(i);
        // The receiver knows the effect by its ID, so it counts it once.
        CHECK(host->service.submit(id, effect.id, deposit(static_cast<std::int64_t>(amount)), [this](Reply reply) { stored(reply); }) == Admission::Accepted);
    }
    void stored(const Reply& reply) {
        std::lock_guard<std::mutex> guard(lock);
        if (reply.status != Status::Committed) { lost = true; return; }  // The disk failed.
        (void)host->service.confirm(waiting.front().first, waiting.front().second);
        waiting.pop_front();
        if (waiting.empty()) idle.notify_all();
        else send();
    }
};

static int run(const std::string& file, std::size_t count, bool commands) {
    Collector collector;
    // On other computers, each command waits for the network. So several at once are faster.
    std::vector<std::unique_ptr<Storage>> stores;
    for (int i = 0; i < (LEASES ? 4 : 1); ++i) stores.push_back(std::make_unique<TestStorage>(file, "tenant-a"));
    Host host(std::move(stores), count + 1, 0, [&](ActorId from, const Effect& effect) { collector.add(from, effect); });
    collector.host = &host;
    collector.id = host.ready("collector");
    Replies created;
    host.submit(collector.id, "open", open_account("collector"), created);
    struct Account {
        ActorId id;
        std::string name;
        std::int64_t done = 0;
    };
    std::vector<Account> accounts(count);
    // Each reply sends the next command, and a line says what was acknowledged.
    std::function<void(Account&)> next = [&](Account& account) {
        const std::int64_t n = account.done + 1;
        Bytes command = n == 1 ? open_account(account.name) : n % 3 ? deposit(n) : withdraw(1);
        CHECK(host.service.submit(account.id, "op-" + std::to_string(n), std::move(command), [&, n](Reply reply) {
            if (reply.status == Status::OutcomeUnknown || reply.status == Status::Unavailable || reply.status == Status::Stale) {
                // The journal failed, or the account has another owner. This one stops, and
                // the driver decides if that is right.
                std::fprintf(stderr, "%s: %s\n", account.name.c_str(), reply.detail.c_str());
                std::printf("lost %s %lld 0\n", account.name.c_str(), static_cast<long long>(n));
                return;
            }
            CHECK(is(reply, Status::Committed, n + 1));
            std::printf("ack %s %lld %lld\n", account.name.c_str(), static_cast<long long>(n), static_cast<long long>(balance(*reply.state)));
            account.done = n;
            next(account);
        }) == Admission::Accepted);
    };
    Waiting<int> opened;
    for (std::size_t i = 0; i < count; ++i) {
        Account& account = accounts[i];
        account.name = "account-" + std::to_string(i);
        CHECK(host.service.open(atto_event_sourced_program_v1, account.name, [&](const Opened& now) {
            CHECK(now.error.empty());
            account.done = now.version ? now.version - 1 : 0;
            std::printf("open %s %lld %lld\n", account.name.c_str(), static_cast<long long>(account.done), static_cast<long long>(balance(now.state)));
            if (commands) next(account);
            opened.put(1);
        }, account.id) == Admission::Accepted);
    }
    if (commands) for (;;) pause();
    opened.wait(count);
    created.wait(1);
    // An account answers this retry after it has sent the effects that its start found.
    for (const Account& account : accounts)
        if (account.done > 0) CHECK(host.ask(account.id, "op-1", open_account(account.name)).duplicate);
    collector.wait();
    CHECK(!collector.lost);
    return 0;
}

int main(int count, char** args) {
    std::setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
    if (count == 4) return run(args[2], static_cast<std::size_t>(std::atoll(args[3])), std::string(args[1]) == "run");
    if (count != 3) return 64;
    // With leases, nobody can take an actor from an owner that is still there.
    struct Check { const char* name; void (*run)(const std::string&); bool takes_over = false; };
    const Check checks[] = {
        {"other actors run while one waits for the disk", other_actors_run},
        {"an actor takes one command at a time, in order", one_at_a_time},
        {"a closed actor's lane is used again", lanes_are_used_again},
        {"only the newest owner writes", only_the_newest_owner_writes, true},
        {"effects are sent until they are confirmed", effects_are_sent_until_confirmed, true},
        {"an actor is stopped while storage writes", stopped_while_writing},
        {"a storage queue that is too small is refused", small_storage_queue_is_refused},
        {"shutdown finishes the queue", shutdown_finishes_the_queue},
        {"a start waits for the last owner", waits_for_the_last_owner},
        {"a failed start lets the next owner in", a_failed_start_is_released},
        {"several stores work at the same time", several_stores_work_at_the_same_time}};
    int file = 0;
    for (const Check& check : checks) {
        ++file;
        if (LEASES && check.takes_over) continue;
        check.run(std::string(args[2]) + "/check-" + std::to_string(file) + ".db");
        std::printf("ok %s\n", check.name);
    }
    return 0;
}
