// Hot upgrade of a tenant's actors, with real libraries. Run one case by name: tenant_vm_upgrade_test LIBRARIES... [case]
#include "oreslang/runtime/TenantVm.hpp"
#include "oreslang/runtime/TenantVmGuestLoader.hpp"
#include "upgrade_guest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

using namespace oreslang::runtime::vm;
using Bytes = std::vector<std::uint8_t>;
using Ms = std::chrono::milliseconds;

namespace {
std::atomic<int> failures{0};
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "  FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)
#define CHECK_EQ(a, b) do { const long long va = static_cast<long long>(a), vb = static_cast<long long>(b); \
    if (va != vb) { std::fprintf(stderr, "  FAIL line %d: %s is %lld, want %lld\n", __LINE__, #a, va, vb); ++failures; } } while (0)
#define CHECK_STATUS(actual, want) do { const Status va = (actual); \
    if (va != (want)) { std::fprintf(stderr, "  FAIL line %d: got %s, want %s\n", __LINE__, to_string(va), to_string(want)); ++failures; } } while (0)

const Ms patient{20000};
std::vector<std::string> libraries; // version 1, 2, and 3, which needs more memory

GuestVersion loaded(std::size_t number) {
    const std::string& path = libraries.at(number - 1);
    std::ifstream in(path, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    LoadedGuest guest = load_guest_library(path, sha256_hex(bytes.data(), bytes.size()));
    if (!guest.error.empty() || !guest.contract) {
        std::fprintf(stderr, "cannot load %s: %s\n", path.c_str(), guest.error.c_str());
        std::exit(1);
    }
    return {guest.module, guest.owner, guest.contract};
}

// The same, loaded once: macOS takes long to check a new library.
GuestVersion version(std::size_t number) {
    static const GuestVersion all[] = {loaded(1), loaded(2), loaded(3)};
    return all[number - 1];
}

// A version with something changed about it. It owns the changed tables.
struct Changed {
    std::vector<OresVmGuestKind> kinds;
    std::vector<AttoVmKindContract> contracts;
    std::shared_ptr<const void> library;
    OresVmGuestModule module{};
    AttoVmGuestContract contract{};
    std::uint32_t start_bytes = sizeof(long long);
    std::vector<std::vector<TallyMessage>> messages; // those of a kind that changed
    void takes(std::uint32_t kind, std::vector<TallyMessage> all) {
        messages.push_back(std::move(all)); // the lists themselves do not move
        contracts[kind].message_count = static_cast<std::uint32_t>(messages.back().size());
        contracts[kind].messages = reinterpret_cast<const std::uint8_t*>(messages.back().data());
    }
    // The actors with a tally keep these fields: a name, the forms of its cells, and whether it has a literal.
    struct Keeps { std::uint8_t name; const char* forms; bool literal; };
    struct Block { bool downgrade; std::vector<Keeps> others; };
    std::vector<std::vector<AttoVmField>> lists;
    std::vector<AttoVmBlock> blocks;
    const AttoVmField* listed(const std::vector<Keeps>& fields) {
        std::vector<AttoVmField> all;
        for (const Keeps& field : fields)
            all.push_back({{field.name}, static_cast<std::uint32_t>(std::strlen(field.forms)), field.forms, field.literal});
        lists.push_back(std::move(all));
        return lists.back().data();
    }
    void keeps(std::uint8_t state, const std::vector<Keeps>& fields, const std::vector<Block>& ways = {}) {
        AttoVmKindContract& tally = contracts[KIND_TALLY];
        tally.state_digest[0] = state;
        tally.migrate_at = TALLY_MIGRATE_AT;
        tally.field_count = static_cast<std::uint32_t>(fields.size());
        tally.fields = listed(fields);
        for (const Block& way : ways) blocks.push_back({way.downgrade, static_cast<std::uint32_t>(way.others.size()), listed(way.others)});
        tally.block_count = static_cast<std::uint32_t>(blocks.size());
        tally.blocks = blocks.data();
    }
    // The kind takes only these.
    void takes_only(std::uint32_t kind, std::initializer_list<long long> starts) {
        std::vector<TallyMessage> all;
        for (const long long start : starts) all.push_back({start, {1}});
        takes(kind, std::move(all));
    }
};
template <class Change>
GuestVersion changed(std::size_t number, Change change) {
    const GuestVersion from = version(number);
    auto all = std::make_shared<Changed>();
    all->library = from.module_owner;
    all->kinds.assign(from.module->kinds, from.module->kinds + from.module->kind_count);
    all->contracts.assign(from.contract->kinds, from.contract->kinds + from.contract->kind_count);
    change(*all);
    all->module = {ORES_VM_GUEST_ABI_VERSION, static_cast<std::uint32_t>(all->kinds.size()), all->kinds.data()};
    all->contract = {ATTO_VM_CONTRACT_VERSION, static_cast<std::uint32_t>(all->contracts.size()), all->contracts.data(), all->start_bytes};
    return {&all->module, all, &all->contract};
}

Bytes message(std::int64_t what, std::int64_t a = 0, std::int64_t b = 0) {
    const std::int64_t words[] = {what, a, b};
    Bytes out(sizeof words);
    std::memcpy(out.data(), words, sizeof words);
    return out;
}
Tally told(const TurnResult& result) {
    Tally tally{};
    tally.version = -1;
    if (result.status == Status::Ok && result.payload.size() == sizeof tally) std::memcpy(&tally, result.payload.data(), sizeof tally);
    return tally;
}

struct Tenant {
    TenantVmHost& host;
    VmHandle vm;
    Tenant(TenantVmHost& h, GuestVersion code, const std::string& id = "t", VmLimits limits = {}, std::uint32_t deadline_ms = 5000) : host(h) {
        VmSpec spec;
        spec.tenant_id = id;
        spec.module = code.module;
        spec.module_owner = std::move(code.module_owner);
        spec.contract = code.contract;
        spec.limits = limits;
        spec.limits.turn_deadline_ms = deadline_ms;
        spec.limits.restart_backoff_ms = 0;
        spec.limits.mailbox_capacity = 4096;
        auto opened = host.open(std::move(spec));
        CHECK_STATUS(opened.status, Status::Ok);
        vm = opened.handle;
    }
    VmActor spawn(std::uint32_t kind = KIND_TALLY) {
        auto spawned = host.spawn_actor(vm, kind);
        CHECK_STATUS(spawned.status, Status::Ok);
        return spawned.actor;
    }
    Tally ask(const VmActor& actor, std::int64_t what, std::int64_t a = 0, std::int64_t b = 0) {
        const auto result = host.call(actor, message(what, a, b)).get();
        CHECK_STATUS(result.status, Status::Ok);
        return told(result);
    }
    VmUpgradeResult upgrade(GuestVersion next, Ms patience = patient) { return host.upgrade(vm, std::move(next), patience); }
    void until_running(std::size_t turns) {
        std::size_t running = host.snapshot(vm).running;
        for (int i = 0; i < 20000 && running != turns; ++i) {
            std::this_thread::sleep_for(Ms(1));
            running = host.snapshot(vm).running;
        }
        CHECK_EQ(running, turns);
    }
    void until_upgrading() {
        for (int i = 0; i < 20000 && !host.snapshot(vm).upgrading; ++i) std::this_thread::sleep_for(Ms(1));
        CHECK(host.snapshot(vm).upgrading);
    }
};

void actors_go_on_with_the_new_code() {
    TenantVmHost host;
    Tenant t(host, version(1));
    const VmActor a = t.spawn(), fresh = t.spawn();
    CHECK_EQ(t.ask(a, TALLY_ADD, 5).version, 1);
    CHECK_EQ(host.snapshot(t.vm).code_generation, 1);
    const auto done = t.upgrade(version(2));
    CHECK_STATUS(done.status, Status::Ok);
    CHECK_EQ(done.switched, 2);
    CHECK_EQ(done.left, 0);
    CHECK_EQ(done.code_generation, 2);
    const Tally after = t.ask(a, TALLY_ADD, 7);
    CHECK_EQ(after.version, 2);
    CHECK_EQ(after.total, 12);
    CHECK_EQ(after.starts, 1); // not again
    CHECK_EQ(after.dirty, 0);  // nothing of what the old code left in memory
    CHECK_EQ(t.ask(fresh, TALLY_ADD, 1).starts, 1); // it had never run, so it starts now
    // A restart goes back to the last turn, on the new code.
    CHECK_STATUS(host.call(a, message(TALLY_ADD_THEN_TRAP, 100)).get().status, Status::ActorRestarted);
    const Tally restarted = t.ask(a, TALLY_READ);
    CHECK_EQ(restarted.version, 2);
    CHECK_EQ(restarted.total, 12);
    CHECK_EQ(restarted.starts, 2);
    // Nor does the hook run again for an actor that had no turn on the code between.
    CHECK_STATUS(t.upgrade(version(1)).status, Status::Ok);
    CHECK_STATUS(t.upgrade(version(2)).status, Status::Ok);
    CHECK_EQ(t.ask(a, TALLY_READ).starts, 2);
    CHECK_EQ(t.ask(fresh, TALLY_READ).starts, 1);
    // Back is one more upgrade.
    CHECK_EQ(t.upgrade(version(1)).code_generation, 5);
    CHECK_EQ(t.ask(a, TALLY_ADD, 1).version, 1);
    CHECK_EQ(t.ask(a, TALLY_READ).total, 13);
    CHECK_EQ(host.snapshot(t.vm).code_generation, 5);
}

void a_restart_right_after_the_switch_loses_nothing() {
    TenantVmHost host;
    Tenant t(host, version(1));
    const VmActor a = t.spawn();
    t.ask(a, TALLY_ADD, 5);
    CHECK_STATUS(t.upgrade(version(2)).status, Status::Ok);
    CHECK_STATUS(host.call(a, message(TALLY_ADD_THEN_TRAP, 100)).get().status, Status::ActorRestarted);
    const Tally now = t.ask(a, TALLY_READ);
    CHECK_EQ(now.total, 5);
    CHECK_EQ(now.version, 2);
    CHECK_EQ(now.dirty, 0);
}

void waiting_mail_goes_to_the_new_code_in_order() {
    TenantVmHost host;
    Tenant t(host, version(1));
    const VmActor busy = t.spawn(), a = t.spawn();
    t.ask(a, TALLY_ADD, 1);
    auto spinning = host.call(busy, message(TALLY_SPIN)); // until its deadline, and the upgrade waits for it
    t.until_running(1);
    std::atomic<bool> returned{false};
    std::thread upgrading([&] {
        CHECK_STATUS(t.upgrade(version(2)).status, Status::Ok);
        returned = true;
    });
    t.until_upgrading();
    std::vector<std::future<TurnResult>> waiting;
    for (int i = 1; i <= 10; ++i) waiting.push_back(host.call(a, message(TALLY_ADD, 1)));
    CHECK(!returned);
    CHECK_STATUS(t.upgrade(version(2)).status, Status::Busy); // one at a time
    CHECK_STATUS(spinning.get().status, Status::ActorRestarted);
    for (int i = 1; i <= 10; ++i) {
        const Tally reply = told(waiting[i - 1].get());
        CHECK_EQ(reply.version, 2);
        CHECK_EQ(reply.total, 1 + i);
    }
    upgrading.join();
}

void an_impatient_upgrade_changes_nothing() {
    TenantVmHost host;
    Tenant t(host, version(1));
    const VmActor busy = t.spawn(), a = t.spawn();
    auto spinning = host.call(busy, message(TALLY_SPIN));
    t.until_running(1);
    GuestVersion next = loaded(2);
    const std::weak_ptr<const void> library = next.module_owner;
    CHECK_STATUS(t.upgrade(std::move(next), Ms(20)).status, Status::Busy);
    CHECK(library.expired());
    CHECK_EQ(t.ask(a, TALLY_ADD, 1).version, 1); // it runs while the other one still spins
    CHECK_EQ(host.snapshot(t.vm).code_generation, 1);
    spinning.get();
    CHECK_STATUS(t.upgrade(version(2), Ms(0)).status, Status::Ok); // nothing to wait for
}

void other_tenants_do_not_wait() {
    HostLimits two;
    two.carriers = 2;
    TenantVmHost host(two);
    Tenant t(host, version(1)), other(host, version(1), "other");
    const VmActor busy = t.spawn(), b = other.spawn();
    auto spinning = host.call(busy, message(TALLY_SPIN));
    t.until_running(1);
    for (int i = 0; i < 100; ++i) host.call(t.spawn(), message(TALLY_ADD, 1));
    std::atomic<bool> returned{false};
    std::thread upgrading([&] {
        CHECK_STATUS(t.upgrade(version(2)).status, Status::Ok);
        returned = true;
    });
    t.until_upgrading();
    int answered = 0;
    while (!returned) {
        CHECK_EQ(other.ask(b, TALLY_ADD, 1).version, 1);
        ++answered;
    }
    CHECK(answered > 10);
    upgrading.join();
    spinning.get();
}

void what_does_not_fit_is_refused() {
    TenantVmHost host;
    VmLimits limits;
    limits.heap_bytes = 1 << 20;
    Tenant t(host, version(1), "t", limits);
    const VmActor a = t.spawn(), together = t.spawn(KIND_TOGETHER), main = t.spawn(KIND_MAIN);
    t.ask(a, TALLY_ADD, 5);
    const auto before = host.snapshot(t.vm);
    const auto refused = [&](Status want, std::uint32_t kind, GuestVersion next) {
        const auto result = t.upgrade(std::move(next));
        CHECK_STATUS(result.status, want);
        CHECK_EQ(result.kind, kind);
        const Tally now = t.ask(a, TALLY_ADD, 0);
        CHECK_EQ(now.version, 1);
        CHECK_EQ(now.total, 5);
        CHECK_EQ(now.starts, 1);
        CHECK_EQ(host.snapshot(t.vm).used_bytes, before.used_bytes);
        CHECK_EQ(host.snapshot(t.vm).code_generation, 1);
    };
    const auto none = [](Changed&) {};
    GuestVersion silent = version(2);
    silent.contract = nullptr;
    refused(Status::NoContract, 0, silent);
    refused(Status::NoContract, 0, changed(2, [](Changed& c) { c.contracts.pop_back(); }));
    refused(Status::NoContract, 0, changed(2, [](Changed& c) { c.contracts[KIND_MAIN].state_digest[9] = 1; })); // it stores nothing
    refused(Status::NoContract, 0, changed(2, [](Changed& c) { c.contracts[KIND_TALLY].taken_over_at = 2; }));
    refused(Status::NoContract, 0, changed(2, [](Changed& c) { c.contracts[KIND_TALLY].taken_over_at = c.kinds[KIND_TALLY].instance_bytes; }));
    const auto with = [&](std::initializer_list<long long> starts) {
        return changed(2, [&](Changed& c) { c.takes_only(KIND_TALLY, starts); });
    };
    refused(Status::NoContract, 0, with({TALLY_READ, TALLY_ADD})); // not in order
    refused(Status::NoContract, 0, with({TALLY_READ, TALLY_READ}));
    refused(Status::NoContract, 0, changed(2, [](Changed& c) { c.contracts[KIND_TALLY].messages = nullptr; }));
    refused(Status::NoContract, 0, changed(2, [](Changed& c) { c.start_bytes = 0; }));
    refused(Status::InterfaceChanged, 0, changed(2, [](Changed& c) { // every message starts with more bytes than before
        c.start_bytes = 64;
        for (auto& kind : c.contracts) kind.message_count = 0;
    }));
    refused(Status::InterfaceChanged, KIND_MAIN, changed(2, [](Changed& c) { c.takes_only(KIND_MAIN, {TALLY_ADD}); })); // it stays on its code
    refused(Status::InvalidArgument, 0, {});
    refused(Status::InvalidArgument, 0, changed(2, [](Changed& c) { c.kinds[KIND_MAIN].flags = 64; }));
    refused(Status::InterfaceChanged, KIND_TOGETHER, changed(2, [](Changed& c) { c.contracts[KIND_TOGETHER].interface_digest[31] = 1; }));
    refused(Status::InterfaceChanged, KIND_MAIN, changed(2, [](Changed& c) { c.contracts.pop_back(); c.kinds.pop_back(); }));
    refused(Status::InterfaceChanged, KIND_TALLY, changed(2, [](Changed& c) { c.kinds[KIND_TALLY].scratch_bytes -= 8; }));
    refused(Status::StateChanged, KIND_TALLY, changed(2, [](Changed& c) { c.contracts[KIND_TALLY].state_digest[31] = 1; }));
    refused(Status::StateChanged, KIND_TALLY, changed(2, [](Changed& c) { c.contracts[KIND_TALLY].state_digest[0] = 0; }));
    refused(Status::StateChanged, KIND_TOGETHER, changed(2, [](Changed& c) { c.kinds[KIND_TOGETHER].stored_bytes = 16; }));
    // The first actor would fit, and has to give back what it got.
    refused(Status::HeapBudget, KIND_TOGETHER, changed(2, [](Changed& c) {
        c.kinds[KIND_TALLY].state_bytes *= 2;
        c.kinds[KIND_TOGETHER].state_bytes = 1 << 20;
    }));
    refused(Status::HeapBudget, KIND_TOGETHER, changed(2, [](Changed& c) { c.kinds[KIND_TOGETHER].instance_bytes = 1 << 20; }));
    // Form of state matters only where there is state. And there can be more kinds than before.
    host.stop_actor(together);
    host.stop_actor(main);
    CHECK_STATUS(t.upgrade(changed(2, [](Changed& c) {
        c.contracts[KIND_TOGETHER].state_digest[31] = 1;
        c.kinds.push_back(c.kinds[KIND_TALLY]);
        c.contracts.push_back(c.contracts[KIND_TALLY]);
    })).status, Status::Ok);
    CHECK_EQ(t.ask(t.spawn(3), TALLY_ADD, 1).version, 2);
    CHECK_STATUS(t.upgrade(changed(1, none)).status, Status::InterfaceChanged); // it would lose one

    // A version that cannot be upgraded.
    GuestVersion closed = version(1);
    closed.contract = nullptr;
    Tenant u(host, closed, "u");
    CHECK_STATUS(u.upgrade(version(2)).status, Status::NoContract);
}

// A version that lacks the last kinds fits once no actor needs them.
void the_last_kind_can_go() {
    TenantVmHost host;
    const auto with_guard = [](Changed& c) {
        c.kinds.push_back(c.kinds[KIND_TALLY]);
        c.contracts.push_back(c.contracts[KIND_TALLY]);
        c.contracts.back().interface_digest[0] = 4;
    };
    const std::uint32_t guard = KIND_MAIN + 1;
    const GuestVersion two = version(1), three = changed(2, with_guard);
    const GuestVersion other = changed(3, [&](Changed& c) { with_guard(c); c.contracts.back().interface_digest[0] = 5; });
    CHECK_STATUS(check_upgrade(two, three).status, Status::Ok);
    CHECK_STATUS(check_upgrade(three, two).status, Status::Ok);
    CHECK_STATUS(check_upgrade(three, other).status, Status::InterfaceChanged);
    CHECK_EQ(check_upgrade(three, other).kind, guard);

    Tenant t(host, two);
    const VmActor a = t.spawn(), early_main = t.spawn(KIND_MAIN);
    const auto refused = [&] {
        const auto before = host.snapshot(t.vm);
        const auto result = t.upgrade(two);
        CHECK_STATUS(result.status, Status::InterfaceChanged);
        CHECK_EQ(result.kind, guard);
        CHECK_EQ(host.snapshot(t.vm).used_bytes, before.used_bytes);
        CHECK_EQ(host.snapshot(t.vm).code_generation, before.code_generation);
        CHECK_EQ(t.ask(a, TALLY_ADD, 1).version, 2);
    };
    for (int round = 0; round < 3; ++round) {
        CHECK_STATUS(host.spawn_actor(t.vm, guard).status, Status::BadKind);
        CHECK_STATUS(t.upgrade(three).status, Status::Ok);
        const VmActor added = t.spawn(guard);
        CHECK_EQ(t.ask(added, TALLY_ADD, 7).total, 7); // not what an earlier one had
        refused();
        // One that stops still does the work it has.
        std::vector<std::future<TurnResult>> waiting;
        for (int i = 0; i < 50; ++i) waiting.push_back(host.call(added, message(TALLY_ADD, 1)));
        CHECK_STATUS(host.stop_actor(added), Status::Ok);
        for (auto& reply : waiting) CHECK_STATUS(reply.get().status, Status::Ok);
        // This main could start one, and the early one cannot.
        const VmActor main = t.spawn(KIND_MAIN);
        refused();
        CHECK_STATUS(host.stop_actor(main), Status::Ok);
        ServiceQueue queue;
        const auto service = host.spawn_service(t.vm, guard, queue, 1);
        CHECK_STATUS(service.status, Status::Ok);
        refused();
        CHECK_STATUS(host.stop_actor(service.actor), Status::Ok);
        const auto back = t.upgrade(two);
        CHECK_STATUS(back.status, Status::Ok);
        CHECK_EQ(back.left, 1);
        CHECK_EQ(t.ask(a, TALLY_READ).version, 1);
        CHECK_EQ(t.ask(a, TALLY_READ).total, 3 * (round + 1));
        CHECK_STATUS(host.call(added, message(TALLY_READ)).get().status, Status::UnknownActor);
    }
    CHECK_EQ(told(host.call(early_main, message(0)).get()).version, 1);

    // One that stayed on the code with the kind, two versions later.
    Tenant u(host, three, "u");
    const VmActor main = u.spawn(KIND_MAIN);
    CHECK_STATUS(u.upgrade(changed(1, with_guard)).status, Status::Ok);
    CHECK_STATUS(u.upgrade(two).status, Status::InterfaceChanged);
    CHECK_STATUS(host.stop_actor(main), Status::Ok);
    CHECK_STATUS(u.upgrade(two).status, Status::Ok);
}

// Chapter 27 of the specification, rules 10, 12 and 19.
void old_mail_finishes_on_the_old_code() {
    TenantVmHost host;
    Tenant t(host, version(1), "t", {}, 2000);
    // The next version has no TALLY_READ and no TALLY_SPIN, and has TALLY_LATER.
    const GuestVersion next = changed(2, [](Changed& c) {
        c.takes_only(KIND_TALLY, {TALLY_ADD, TALLY_SEND_ADD, TALLY_ADD_THEN_TRAP, TALLY_SPAWN, TALLY_LATER});
        c.takes_only(KIND_TOGETHER, {TALLY_READ});
    });
    CHECK_STATUS(check_upgrade(version(1), next).status, Status::Ok);
    CHECK_STATUS(check_upgrade(next, version(1)).status, Status::Ok);
    const VmActor busy = t.spawn(), a = t.spawn(), b = t.spawn(), together = t.spawn(KIND_TOGETHER), slow = t.spawn();
    auto spinning = host.call(busy, message(TALLY_SPIN)); // it lets mail pile up
    t.until_running(1);
    std::thread upgrading([&] {
        const auto done = t.upgrade(next);
        CHECK_STATUS(done.status, Status::Ok);
        CHECK_EQ(done.switched, 5);
    });
    t.until_upgrading();
    const auto call = [&](const VmActor& actor, std::int64_t what, std::int64_t a_ = 0, std::int64_t b_ = 0) { return host.call(actor, message(what, a_, b_)); };
    std::vector<std::future<TurnResult>> to_a, to_b, to_together;
    for (const int what : {TALLY_ADD, TALLY_READ, TALLY_ADD, TALLY_READ, TALLY_ADD, TALLY_ADD}) to_a.push_back(call(a, what, 1));
    for (int i = 0; i < 3; ++i) to_b.push_back(call(b, TALLY_ADD, 1)); // none of it is old
    for (int i = 0; i < 40; ++i) to_together.push_back(call(together, i % 3 ? TALLY_READ : TALLY_ADD, 1)); // the last old one is number 39
    auto last = call(slow, TALLY_SPIN); // old, and it keeps the upgrade waiting
    auto behind = call(slow, TALLY_ADD, 1);
    CHECK_STATUS(spinning.get().status, Status::ActorRestarted);

    const std::int64_t want[] = {1, 1, 1, 1, 2, 2}, total[] = {1, 1, 2, 2, 3, 4};
    for (int i = 0; i < 4; ++i) {
        const Tally reply = told(to_a[i].get());
        CHECK_EQ(reply.version, want[i]);
        CHECK_EQ(reply.total, total[i]);
    }
    for (int i = 0; i < 40; ++i) CHECK_EQ(told(to_together[i].get()).version, 1);
    // Meanwhile a message has to suit both versions.
    t.until_running(1);
    CHECK_STATUS(call(a, TALLY_READ).get().status, Status::InterfaceChanged);
    CHECK_STATUS(call(a, TALLY_LATER).get().status, Status::MailboxFull);
    auto both = call(a, TALLY_ADD, 1);
    CHECK(both.wait_for(Ms(50)) == std::future_status::timeout);
    CHECK(to_a[4].wait_for(Ms(0)) == std::future_status::timeout);
    CHECK(to_b[0].wait_for(Ms(0)) == std::future_status::timeout);
    CHECK_STATUS(last.get().status, Status::ActorRestarted);
    CHECK_EQ(told(behind.get()).version, 2);
    for (int i = 4; i < 6; ++i) {
        const Tally reply = told(to_a[i].get());
        CHECK_EQ(reply.version, want[i]);
        CHECK_EQ(reply.total, total[i]);
    }
    CHECK_EQ(told(both.get()).total, 5);
    for (auto& reply : to_b) CHECK_EQ(told(reply.get()).version, 2);
    upgrading.join();
    // And now it has to suit the new one.
    CHECK_STATUS(call(a, TALLY_READ).get().status, Status::InterfaceChanged);
    CHECK_EQ(told(call(a, TALLY_LATER).get()).version, 2);
    CHECK_STATUS(call(a, 99).get().status, Status::InterfaceChanged);
    CHECK_STATUS(host.call(a, Bytes(3)).get().status, Status::GuestError); // no message at all, which is for the guest to say
    CHECK_STATUS(t.upgrade(version(1)).status, Status::Ok);
    CHECK_STATUS(call(a, TALLY_LATER).get().status, Status::InterfaceChanged);
    CHECK_EQ(told(call(a, TALLY_READ).get()).total, 5);
}

// The actors of the tenant get the same answers as the host.
void a_guest_sends_only_what_both_versions_take() {
    TenantVmHost host;
    Tenant t(host, version(1), "t", {}, 400);
    const GuestVersion next = changed(2, [](Changed& c) { c.takes_only(KIND_TALLY, {TALLY_READ}); });
    const VmActor busy = t.spawn(), a = t.spawn(), b = t.spawn();
    const auto to_a = static_cast<std::int64_t>(a.guest_ref());
    CHECK_EQ(t.ask(b, TALLY_SEND_ADD, to_a, 3).said, 3);
    auto spinning = host.call(busy, message(TALLY_SPIN));
    t.until_running(1);
    std::thread upgrading([&] { CHECK_STATUS(t.upgrade(next).status, Status::Ok); });
    t.until_upgrading();
    auto sends = host.call(b, message(TALLY_SEND_ADD, to_a, 3)); // old, and what it sends is not taken any more
    spinning.get();
    CHECK_EQ(told(sends.get()).said, 0);
    upgrading.join();
    CHECK_EQ(t.ask(a, TALLY_READ).total, 3);
    CHECK_EQ(t.ask(a, TALLY_READ).version, 2);
}

// Too much old mail for the time there is: the old code stays, with all of its mail.
void old_mail_that_takes_too_long_keeps_the_old_code() {
    TenantVmHost host;
    Tenant t(host, version(1), "t", {}, 400);
    const GuestVersion next = changed(2, [](Changed& c) { c.takes_only(KIND_TALLY, {TALLY_ADD}); });
    const VmActor busy = t.spawn(), a = t.spawn(), b = t.spawn();
    auto spinning = host.call(busy, message(TALLY_SPIN));
    t.until_running(1);
    std::thread upgrading([&] { CHECK_STATUS(t.upgrade(next, Ms(600)).status, Status::Busy); });
    t.until_upgrading();
    std::vector<std::future<TurnResult>> mail;
    for (const int what : {TALLY_ADD, TALLY_SPIN, TALLY_READ, TALLY_ADD, TALLY_READ}) mail.push_back(host.call(a, message(what, 1)));
    auto other = host.call(b, message(TALLY_ADD, 1));
    upgrading.join();
    spinning.get();
    CHECK_EQ(host.snapshot(t.vm).code_generation, 1);
    CHECK_EQ(t.ask(b, TALLY_READ).version, 1); // taken again at once, while the other one still spins
    CHECK_EQ(told(other.get()).version, 1);
    const Status want[] = {Status::Ok, Status::ActorRestarted, Status::Ok, Status::Ok, Status::Ok};
    for (int i = 0; i < 5; ++i) {
        const TurnResult result = mail[i].get();
        CHECK_STATUS(result.status, want[i]);
        if (i == 4) CHECK_EQ(told(result).total, 2);
    }
    CHECK_STATUS(t.upgrade(next).status, Status::Ok);
    CHECK_EQ(t.ask(a, TALLY_ADD, 1).total, 3);
}

void an_actor_that_ends_over_its_old_mail() {
    TenantVmHost host;
    VmLimits limits;
    limits.restart_budget = 2;
    Tenant t(host, version(1), "t", limits, 400);
    const GuestVersion next = changed(2, [](Changed& c) { c.takes_only(KIND_TALLY, {TALLY_ADD}); });
    const VmActor busy = t.spawn(), a = t.spawn(), b = t.spawn();
    auto spinning = host.call(busy, message(TALLY_SPIN));
    t.until_running(1);
    std::thread upgrading([&] {
        const auto done = t.upgrade(next);
        CHECK_STATUS(done.status, Status::Ok);
        CHECK_EQ(done.switched, 2);
    });
    t.until_upgrading();
    std::vector<std::future<TurnResult>> mail;
    for (int i = 0; i < 6; ++i) mail.push_back(host.call(a, message(TALLY_ADD_THEN_TRAP, 1)));
    auto other = host.call(b, message(TALLY_ADD, 1));
    spinning.get();
    for (int i = 0; i < 6; ++i) CHECK_STATUS(mail[i].get().status, i < 2 ? Status::ActorRestarted : Status::ActorTerminated);
    CHECK_EQ(told(other.get()).version, 2);
    upgrading.join();
}

void a_tenant_can_end_over_its_old_mail() {
    for (const bool killed : {true, false}) {
        TenantVmHost host;
        Tenant t(host, version(1), "t", {}, 400);
        const GuestVersion next = changed(2, [](Changed& c) { c.takes_only(KIND_TALLY, {TALLY_ADD}); });
        const VmActor busy = t.spawn(), a = t.spawn();
        auto spinning = host.call(busy, message(TALLY_SPIN));
        t.until_running(1);
        std::thread upgrading([&] { CHECK_STATUS(t.upgrade(next).status, Status::NotRunning); });
        t.until_upgrading();
        auto old = host.call(a, message(TALLY_SPIN)), behind = host.call(a, message(TALLY_READ));
        spinning.get();
        t.until_running(1);
        if (killed) host.kill(t.vm);
        else CHECK_STATUS(host.begin_shutdown(t.vm), Status::Ok);
        upgrading.join();
        host.wait_closed(t.vm);
        CHECK_STATUS(old.get().status, killed ? Status::TenantFailed : Status::ActorRestarted);
        CHECK_STATUS(behind.get().status, killed ? Status::TenantFailed : Status::Ok);
    }
}

// Another reply makes it another message, and the host's own actors do not change with the guest.
void a_changed_reply_and_a_service() {
    TenantVmHost host;
    Tenant t(host, version(1), "t", {}, 400);
    const GuestVersion next = changed(2, [](Changed& c) { c.takes(KIND_TALLY, {{TALLY_ADD, {1}}, {TALLY_READ, {2}}, {TALLY_SPIN, {1}}}); });
    const VmActor busy = t.spawn(), a = t.spawn();
    ServiceQueue queue;
    const auto service = host.spawn_service(t.vm, KIND_TALLY, queue, 1);
    const auto refused = t.upgrade(next);
    CHECK_STATUS(refused.status, Status::InterfaceChanged);
    CHECK_EQ(refused.kind, KIND_TALLY);
    host.stop_actor(service.actor);
    auto spinning = host.call(busy, message(TALLY_SPIN));
    t.until_running(1);
    std::thread upgrading([&] { CHECK_STATUS(t.upgrade(next).status, Status::Ok); });
    t.until_upgrading();
    auto first = host.call(a, message(TALLY_SPIN)), old = host.call(a, message(TALLY_READ));
    spinning.get();
    t.until_running(1);
    CHECK_STATUS(host.call(a, message(TALLY_READ)).get().status, Status::MailboxFull);
    first.get();
    CHECK_EQ(told(old.get()).version, 1);
    upgrading.join();
    CHECK_EQ(t.ask(a, TALLY_READ).version, 2);
}

// Whatever was accepted is answered, by a version that takes it.
void changed_messages_under_load() {
    TenantVmHost host;
    Tenant t(host, version(1));
    const GuestVersion one = version(1);
    const GuestVersion two = changed(2, [](Changed& c) { c.takes_only(KIND_TALLY, {TALLY_ADD, TALLY_SEND_ADD, TALLY_LATER}); });
    // The host does not look at messages before the first upgrade that changes them.
    CHECK_STATUS(t.upgrade(two).status, Status::Ok);
    CHECK_STATUS(t.upgrade(one).status, Status::Ok);
    std::vector<VmActor> actors;
    for (int i = 0; i < 8; ++i) actors.push_back(t.spawn());
    std::atomic<bool> stop{false};
    std::atomic<long long> added{0}, answered{0}, closed{0}, full{0};
    std::vector<std::thread> drivers;
    for (std::uint32_t n = 0; n < 4; ++n)
        drivers.emplace_back([&, n] {
            for (std::uint32_t round = n; !stop; ++round) {
                std::vector<std::pair<int, std::future<TurnResult>>> sent;
                for (std::uint32_t i = 0; i < 20; ++i) {
                    const int what = (round + i * 7) % 4 == 0 ? TALLY_READ : (round + i * 7) % 4 == 1 ? TALLY_LATER : (i & 1) ? TALLY_ADD : TALLY_SEND_ADD;
                    const auto target = static_cast<std::int64_t>(actors[(round * 3 + i) % 8].guest_ref());
                    const VmActor& actor = actors[(i + round) % 8];
                    sent.emplace_back(what, host.call(actor, what == TALLY_ADD ? message(what, 1) : message(what, target, 2)));
                }
                for (auto& [what, reply] : sent) {
                    const TurnResult result = reply.get();
                    if (result.status == Status::Ok) {
                        const Tally now = told(result);
                        ++answered;
                        if (what == TALLY_ADD) ++added;
                        if (what == TALLY_SEND_ADD) added += now.said;
                        if (what == TALLY_READ) CHECK_EQ(now.version, 1);
                        if (what == TALLY_LATER) CHECK_EQ(now.version, 2);
                    } else {
                        CHECK(what == TALLY_READ || what == TALLY_LATER);
                        CHECK(result.status == Status::InterfaceChanged || result.status == Status::MailboxFull);
                        ++(result.status == Status::MailboxFull ? full : closed);
                    }
                }
            }
        });
    for (int round = 0; round < 300; ++round) {
        CHECK_STATUS(t.upgrade(round % 2 ? one : two).status, Status::Ok);
        std::this_thread::sleep_for(Ms(1));
    }
    stop = true;
    for (auto& driver : drivers) driver.join();
    long long total = 0;
    for (const VmActor& actor : actors) {
        const Tally now = t.ask(actor, TALLY_READ);
        total += now.total;
        CHECK_EQ(now.starts, 1);
        CHECK_EQ(now.dirty, 0);
    }
    CHECK_EQ(total, added.load());
    CHECK_EQ(host.snapshot(t.vm).mail_lost, 0);
    CHECK(answered > 1000 && closed > 0);
    std::printf("  %lld answered, %lld closed, %lld full\n", answered.load(), closed.load(), full.load());
}

void memory_of_another_size() {
    TenantVmHost host;
    Tenant t(host, version(1));
    std::vector<VmActor> actors;
    for (int i = 0; i < 20; ++i) {
        actors.push_back(t.spawn());
        t.ask(actors.back(), TALLY_ADD, i);
    }
    const auto before = host.snapshot(t.vm);
    for (int round = 0; round < 50; ++round) { // the memory of the version before is used again
        CHECK_STATUS(t.upgrade(version(3)).status, Status::Ok);
        CHECK(host.snapshot(t.vm).used_bytes > before.used_bytes);
        for (int i = 0; i < 20; ++i) {
            const Tally now = t.ask(actors[i], TALLY_ADD, 1);
            CHECK_EQ(now.version, 3);
            CHECK_EQ(now.total, i + round + 1);
            CHECK_EQ(now.starts, 1);
            CHECK_EQ(now.dirty, 0);
        }
        CHECK_STATUS(t.upgrade(version(1)).status, Status::Ok);
        CHECK_EQ(host.snapshot(t.vm).used_bytes, before.used_bytes);
    }
    CHECK(host.snapshot(t.vm).committed_bytes < before.committed_bytes + (std::uint64_t{20} << 20));
}

void parallel_turns_switch_together() {
    TenantVmHost host;
    Tenant t(host, version(1));
    const VmActor actor = t.spawn(KIND_TOGETHER);
    std::int64_t sent = 0;
    for (int round = 0; round < 20; ++round) {
        std::vector<std::future<TurnResult>> replies;
        for (int i = 0; i < 200; ++i, ++sent) replies.push_back(host.call(actor, message(0, 1)));
        CHECK_STATUS(t.upgrade(version(round % 2 ? 1 : 2)).status, Status::Ok);
        for (auto& reply : replies) CHECK(told(reply.get()).version > 0);
        const Tally now = told(host.call(actor, message(0, 0)).get());
        CHECK_EQ(now.version, round % 2 ? 1 : 2);
        CHECK_EQ(now.total, sent);
        CHECK(now.by_new <= 201); // what it counts in the cage began again
    }
}

void main_stays_on_its_code_and_keeps_it_loaded() {
    TenantVmHost host;
    GuestVersion first = loaded(1);
    const std::weak_ptr<const void> first_library = first.module_owner;
    Tenant t(host, std::move(first));
    const VmActor main = t.spawn(KIND_MAIN), a = t.spawn();
    GuestVersion second = loaded(2);
    const std::weak_ptr<const void> second_library = second.module_owner;
    auto done = t.upgrade(std::move(second));
    CHECK_STATUS(done.status, Status::Ok);
    CHECK_EQ(done.switched, 1);
    CHECK_EQ(done.left, 1);
    done = t.upgrade(version(1));
    CHECK_EQ(done.left, 1); // still the same one
    CHECK(!first_library.expired());
    CHECK(second_library.expired()); // nobody had stayed on that one, so it is gone when upgrade() returns
    CHECK_STATUS(t.upgrade(version(2)).status, Status::Ok);
    CHECK_EQ(told(host.call(main, message(0)).get()).version, 1);
    CHECK_EQ(told(host.call(t.spawn(KIND_MAIN), message(0)).get()).version, 2);
    CHECK_EQ(t.ask(a, TALLY_ADD, 1).version, 2);
    host.kill(t.vm);
    host.wait_closed(t.vm);
    for (int i = 0; i < 5000 && !first_library.expired(); ++i) std::this_thread::sleep_for(Ms(1)); // a carrier can hold the VM a little longer
    CHECK(first_library.expired());
}

using Fields = std::vector<Changed::Keeps>;
using Blocks = std::vector<Changed::Block>;
GuestVersion keeping(std::size_t number, std::uint8_t state, const Fields& fields, const Blocks& blocks = {}) {
    return changed(number, [&](Changed& c) { c.keeps(state, fields, blocks); });
}
// Before the block that is meant, others that do not fit. So the block has the number that tells the guest what to do.
Blocks number(int way, bool downgrade, const Fields& others) {
    Blocks all(static_cast<std::size_t>(way - 1), {downgrade, {{77, "I", false}}});
    all.push_back({downgrade, others});
    return all;
}
const Fields old_fields{{1, "I", false}}, new_fields{{2, "I", false}};
long long checksum(std::initializer_list<int> cells) {
    long long sum = 0, at = 0;
    for (const int byte : cells) sum += ++at * byte;
    return sum;
}

void a_block_rewrites_the_state() {
    TenantVmHost host;
    Blocks both = number(WAY_TIMES_TEN, false, old_fields);
    for (const auto& back : number(WAY_REFUSE, true, old_fields)) both.push_back(back); // so it is the next number, which keeps the total
    const GuestVersion first = keeping(1, 1, old_fields), next = keeping(2, 2, new_fields, both), larger = keeping(3, 2, new_fields, both);
    Tenant t(host, first);
    std::vector<VmActor> actors;
    for (int i = 0; i < 20; ++i) {
        actors.push_back(t.spawn());
        t.ask(actors.back(), TALLY_ADD, i);
    }
    const VmActor fresh = t.spawn();
    const auto before = host.snapshot(t.vm);
    CHECK_STATUS(check_upgrade(first, next).status, Status::Ok);
    CHECK_STATUS(check_upgrade(next, first).status, Status::Ok);
    const auto done = t.upgrade(next);
    CHECK_STATUS(done.status, Status::Ok);
    CHECK_EQ(done.switched, 21);
    for (int i = 0; i < 20; ++i) {
        const Tally now = t.ask(actors[i], TALLY_ADD, 1);
        CHECK_EQ(now.version, 2);
        CHECK_EQ(now.total, 10 * i + 1);
        CHECK_EQ(now.starts, 1);
        CHECK_EQ(now.dirty, 0);
        CHECK_EQ(now.rewrites, 1);
        CHECK_EQ(now.rewriter, 2);
        CHECK_EQ(now.cells, checksum({'I', 0, 0}));
    }
    // It had stored nothing that could be rewritten, so it starts now.
    const Tally started = t.ask(fresh, TALLY_ADD, 3);
    CHECK_EQ(started.total, 3);
    CHECK_EQ(started.starts, 1);
    CHECK_EQ(started.rewrites, 0);
    CHECK_EQ(host.snapshot(t.vm).actor_restarts, 0);
    // A restart goes back to what was rewritten.
    CHECK_STATUS(host.call(actors[7], message(TALLY_ADD_THEN_TRAP, 100)).get().status, Status::ActorRestarted);
    CHECK_EQ(t.ask(actors[7], TALLY_READ).total, 71);
    // Back: the old version has no block, so the one that goes does it. Its last block, which keeps the total.
    for (int round = 0; round < 10; ++round) {
        CHECK_STATUS(t.upgrade(first).status, Status::Ok);
        CHECK_EQ(host.snapshot(t.vm).used_bytes, before.used_bytes);
        Tally now = t.ask(actors[3], TALLY_READ);
        CHECK_EQ(now.version, 1);
        CHECK_EQ(now.rewriter, round % 2 ? 3 : 2);
        CHECK_EQ(now.way, WAY_REFUSE + 1);
        CHECK_EQ(now.total, 31);
        t.ask(actors[3], TALLY_ADD, -28);
        CHECK_STATUS(t.upgrade(round % 2 ? next : larger).status, Status::Ok);
        now = t.ask(actors[3], TALLY_ADD, 1);
        CHECK_EQ(now.total, 31);
        CHECK_EQ(now.dirty, 0);
    }
    CHECK(host.snapshot(t.vm).committed_bytes < before.committed_bytes + (std::uint64_t{20} << 20));
}

void fields_are_carried_by_name() {
    TenantVmHost host;
    const Fields had{{1, "IS", false}, {2, "B", true}};
    Tenant t(host, keeping(1, 1, had));
    const VmActor a = t.spawn();
    t.ask(a, TALLY_ADD, 5);
    const auto refused = [&](GuestVersion next) {
        const auto result = t.upgrade(std::move(next));
        CHECK_STATUS(result.status, Status::StateChanged);
        CHECK_EQ(result.kind, KIND_TALLY);
        CHECK_EQ(t.ask(a, TALLY_READ).version, 1);
    };
    refused(keeping(2, 2, {{1, "IS", true}}));                                   // one gets lost
    refused(keeping(2, 2, {{1, "IS", true}, {2, "B", true}, {3, "I", false}}));  // one has no value
    refused(keeping(2, 2, {{1, "I", true}, {2, "B", true}}));                    // the same name and another number of cells
    refused(keeping(2, 2, {{1, "IS", true}, {2, "BB", true}}));
    refused(keeping(2, 2, {{3, std::string(65535, 'I').c_str(), true}, {1, "IS", true}, {2, "B", true}})); // a number has two bytes
    refused(changed(2, [&](Changed& c) { c.keeps(2, had); c.contracts[KIND_TALLY].migrate_at = 0; })); // it does not say
    refused(changed(2, [&](Changed& c) { c.keeps(2, had); c.kinds[KIND_TALLY].stored_bytes += 8; }));
    const auto contradicts = [&](void (*change)(AttoVmKindContract&)) {
        CHECK_STATUS(t.upgrade(changed(2, [&](Changed& c) { c.keeps(2, had); change(c.contracts[KIND_TALLY]); })).status, Status::NoContract);
    };
    contradicts([](AttoVmKindContract& c) { c.migrate_at = 2; });
    contradicts([](AttoVmKindContract& c) { c.migrate_at = 1 << 20; });
    contradicts([](AttoVmKindContract& c) { c.fields = nullptr; });
    contradicts([](AttoVmKindContract& c) { c.block_count = 1; c.blocks = nullptr; });

    CHECK_STATUS(t.upgrade(keeping(2, 2, {{2, "B", false}, {3, "III", true}, {1, "IS", false}})).status, Status::Ok);
    const Tally now = t.ask(a, TALLY_ADD, 1);
    CHECK_EQ(now.total, 6);
    CHECK_EQ(now.way, 0);
    CHECK_EQ(now.rewriter, 2);
    CHECK_EQ(now.cells, checksum({'I', 4, 0, 'S', 5, 0, 'B', 0, 0})); // the old order, and the new numbers
    // An actor without any field can get some.
    Tenant u(host, keeping(1, 1, {}), "u");
    const VmActor b = u.spawn();
    u.ask(b, TALLY_ADD, 5);
    CHECK_STATUS(u.upgrade(keeping(2, 2, {{1, "I", true}})).status, Status::Ok);
    CHECK_EQ(u.ask(b, TALLY_READ).rewrites, 1);
}

void a_rewrite_that_fails_changes_nothing() {
    TenantVmHost host;
    Tenant t(host, keeping(1, 1, old_fields), "t", {}, 300);
    std::vector<VmActor> actors;
    for (int i = 0; i < 30; ++i) {
        actors.push_back(t.spawn());
        t.ask(actors.back(), TALLY_ADD, i);
    }
    const auto before = host.snapshot(t.vm);
    for (const int way : {WAY_TRAP, WAY_SPIN, WAY_REFUSE}) {
        const auto result = t.upgrade(keeping(2, 2, new_fields, number(way, false, old_fields)));
        CHECK_STATUS(result.status, Status::GuestError);
        CHECK_EQ(result.kind, KIND_TALLY);
        const auto after = host.snapshot(t.vm);
        CHECK_EQ(after.used_bytes, before.used_bytes);
        CHECK_EQ(after.code_generation, 1);
        CHECK_EQ(after.actor_restarts, 0);
        for (int i = 0; i < 30; ++i) {
            const Tally now = t.ask(actors[i], TALLY_READ);
            CHECK_EQ(now.version, 1);
            CHECK_EQ(now.total, i);
            CHECK_EQ(now.starts, 1);
            CHECK_EQ(now.rewrites, 0);
        }
    }
    CHECK_STATUS(t.upgrade(keeping(2, 2, new_fields, number(WAY_TIMES_TEN, false, old_fields))).status, Status::Ok);
    CHECK_EQ(t.ask(actors[4], TALLY_READ).total, 40);
}

void a_rewrite_cannot_act() {
    TenantVmHost host;
    Tenant t(host, keeping(1, 1, old_fields));
    const VmActor a = t.spawn(), other = t.spawn(); // the other one has reference 1, and `a` has 0
    t.ask(a, TALLY_ADD, 5);
    t.ask(other, TALLY_ADD, 5);
    CHECK_STATUS(t.upgrade(keeping(2, 2, new_fields, number(WAY_CALL_HOST, false, old_fields))).status, Status::Ok);
    for (const VmActor& actor : {a, other}) {
        const Tally now = t.ask(actor, TALLY_READ);
        CHECK_EQ(now.way, WAY_CALL_HOST);
        CHECK_EQ(now.said, 0);
        CHECK_EQ(now.total, 5);
    }
    CHECK_EQ(host.snapshot(t.vm).live_actors, 2);
    CHECK_EQ(host.snapshot(t.vm).inflight, 0);
}

void a_slow_rewrite_ends_with_the_patience() {
    TenantVmHost host;
    Tenant t(host, keeping(1, 1, old_fields), "t", {}, 60000);
    std::vector<VmActor> actors;
    for (int i = 0; i < 10; ++i) {
        actors.push_back(t.spawn());
        t.ask(actors.back(), TALLY_ADD, i);
    }
    const auto start = std::chrono::steady_clock::now();
    std::thread upgrading([&] {
        CHECK_STATUS(t.upgrade(keeping(2, 2, new_fields, number(WAY_SPIN, false, old_fields)), Ms(500)).status, Status::Busy);
    });
    t.until_upgrading();
    auto waiting = host.call(actors[2], message(TALLY_ADD, 1)); // its turn comes afterwards
    const VmActor late = t.spawn();
    upgrading.join();
    CHECK(std::chrono::steady_clock::now() - start < Ms(30000));
    CHECK_EQ(told(waiting.get()).total, 3);
    CHECK_EQ(t.ask(late, TALLY_ADD, 1).version, 1);
    CHECK_EQ(t.ask(actors[9], TALLY_READ).rewrites, 0);
}

void a_tenant_can_end_while_states_are_rewritten() {
    for (const bool killed : {true, false}) {
        TenantVmHost host;
        Tenant t(host, keeping(1, 1, old_fields), "t", {}, 60000);
        const VmActor a = t.spawn(), b = t.spawn();
        t.ask(a, TALLY_ADD, 5);
        t.ask(b, TALLY_ADD, 5);
        std::thread upgrading([&] {
            CHECK_STATUS(t.upgrade(keeping(2, 2, new_fields, number(WAY_SPIN, false, old_fields))).status, Status::NotRunning);
        });
        t.until_running(2);
        if (killed) host.kill(t.vm);
        else host.begin_shutdown(t.vm);
        upgrading.join();
        host.wait_closed(t.vm);
    }
    // Code whose faults could have touched its siblings ends the tenant, as in any other turn.
    TenantVmHost host;
    const auto unchecked = [](Changed& c) { c.kinds[KIND_TALLY].flags = ORES_VM_KIND_COMMITS; };
    Tenant t(host, changed(1, [&](Changed& c) { c.keeps(1, old_fields); unchecked(c); }));
    t.ask(t.spawn(), TALLY_ADD, 5);
    CHECK_STATUS(t.upgrade(changed(2, [&](Changed& c) { c.keeps(2, new_fields, number(WAY_TRAP, false, old_fields)); unchecked(c); })).status,
                 Status::NotRunning);
    CHECK_EQ(static_cast<int>(host.wait_closed(t.vm).reason), static_cast<int>(FailReason::Trap));
}

void a_rewrite_stays_in_the_memory_of_the_tenant() {
    TenantVmHost host;
    const GuestVersion first = keeping(1, 1, old_fields), next = keeping(2, 2, new_fields, number(WAY_TIMES_TEN, false, old_fields));
    VmLimits limits;
    limits.heap_bytes = 1 << 20;
    Tenant t(host, first, "t", limits);
    std::vector<VmActor> actors;
    for (;;) {
        auto spawned = host.spawn_actor(t.vm, KIND_TALLY);
        if (spawned.status != Status::Ok) break;
        actors.push_back(spawned.actor);
        t.ask(actors.back(), TALLY_ADD, 5);
    }
    const auto before = host.snapshot(t.vm);
    const auto full = t.upgrade(next);
    CHECK_STATUS(full.status, Status::HeapBudget);
    CHECK_EQ(t.ask(actors[0], TALLY_READ).version, 1);
    CHECK_EQ(host.snapshot(t.vm).used_bytes, before.used_bytes);
    CHECK_STATUS(host.stop_actor(actors.back()), Status::Ok); // the place of one is enough
    CHECK_STATUS(t.upgrade(next).status, Status::Ok);
    CHECK_EQ(t.ask(actors[0], TALLY_READ).total, 50);
    CHECK_STATUS(host.spawn_actor(t.vm, KIND_TALLY).status, Status::Ok); // and it can be used again
}

void rewrites_under_load() {
    TenantVmHost host;
    std::atomic<long long> rewrites{0};
    std::vector<std::thread> tenants;
    for (int n = 0; n < 4; ++n)
        tenants.emplace_back([&, n] {
            // Up by name, with a literal for the new field, and back with the block of the version that goes.
            const Fields more{{9, "S", true}, {1, "I", false}};
            const GuestVersion first = keeping(1, 1, old_fields), next = keeping(n % 2 ? 2 : 3, 2, more, number(7, true, old_fields));
            Tenant t(host, first, "t" + std::to_string(n));
            std::vector<VmActor> actors;
            for (int i = 0; i < 8; ++i) {
                actors.push_back(t.spawn());
                t.ask(actors.back(), TALLY_READ); // so that it has something to rewrite
            }
            std::atomic<bool> stop{false};
            std::atomic<long long> sent{0};
            std::thread driver([&] {
                for (std::uint32_t i = 0; !stop; ++i) {
                    const auto target = static_cast<std::int64_t>(actors[(i * 5 + 3) % 8].guest_ref());
                    const auto r = host.call(actors[i % 8], message(TALLY_SEND_ADD, target, 1 + i % 20)).get();
                    CHECK_STATUS(r.status, Status::Ok);
                    sent += told(r).said;
                }
            });
            std::thread spawner([&] { // actors come and go meanwhile
                while (!stop) {
                    const VmActor one = t.spawn();
                    CHECK_EQ(t.ask(one, TALLY_ADD, 1).total, 1);
                    CHECK_EQ(t.ask(one, TALLY_ADD, 1).total, 2);
                    CHECK_STATUS(host.stop_actor(one), Status::Ok);
                }
            });
            for (int round = 0; round < 40; ++round) {
                CHECK_STATUS(t.upgrade(round % 2 ? first : next).status, Status::Ok);
                std::this_thread::sleep_for(Ms(1));
            }
            stop = true;
            driver.join();
            spawner.join();
            long long total = 0;
            for (const VmActor& actor : actors) {
                const Tally now = t.ask(actor, TALLY_READ);
                total += now.total;
                rewrites += now.rewrites;
                CHECK_EQ(now.version, 1);
                CHECK_EQ(now.dirty, 0);
                CHECK_EQ(now.starts, 1);
            }
            CHECK_EQ(total, sent.load());
        });
    for (auto& tenant : tenants) tenant.join();
    CHECK_EQ(rewrites, 4 * 8 * 40);
    CHECK_EQ(host.stats().wild_accesses, 0);
    std::printf("  %lld states rewritten\n", rewrites.load());
}

void services_stay_who_they_are() {
    TenantVmHost host;
    ServiceQueue queue;
    Tenant t(host, version(1));
    const VmActor a = t.spawn();
    const auto service = host.spawn_service(t.vm, KIND_TALLY, queue, 42);
    CHECK_STATUS(service.status, Status::Ok);
    CHECK_EQ(t.ask(a, TALLY_SEND_ADD, static_cast<std::int64_t>(service.actor.guest_ref()), 2).said, 2);
    ServiceMail before, after;
    CHECK(queue.take(before)); // open during the upgrade
    const auto done = t.upgrade(version(2));
    CHECK_STATUS(done.status, Status::Ok);
    CHECK_EQ(done.switched, 1);
    CHECK_EQ(done.left, 0); // the host does its work
    CHECK_EQ(t.ask(a, TALLY_SEND_ADD, static_cast<std::int64_t>(service.actor.guest_ref()), 1).said, 1);
    CHECK_STATUS(before.answer(message(TALLY_ADD, 10)), Status::Ok);
    for (int i = 0; i < 2; ++i) {
        CHECK(queue.take(after));
        CHECK_EQ(after.token, 42);
        CHECK_EQ(after.sender_kind, KIND_TALLY);
        CHECK_STATUS(after.answer(message(TALLY_ADD, 100)), Status::Ok);
    }
    const Tally now = t.ask(a, TALLY_READ);
    CHECK_EQ(now.total, 210);
    CHECK_EQ(now.by_new, 3);
}

void a_tenant_can_end_while_an_upgrade_waits() {
    for (const bool killed : {true, false}) {
        TenantVmHost host;
        Tenant t(host, version(1));
        const VmActor busy = t.spawn();
        auto spinning = host.call(busy, message(TALLY_SPIN));
        t.until_running(1);
        std::thread upgrading([&] { CHECK_STATUS(t.upgrade(version(2)).status, Status::NotRunning); });
        t.until_upgrading();
        if (killed) host.kill(t.vm);
        else host.begin_shutdown(t.vm);
        upgrading.join();
        host.wait_closed(t.vm);
        CHECK_STATUS(t.upgrade(version(2)).status, Status::StaleHandle);
    }
}

void a_listener_cannot_upgrade() {
    TenantVmHost host;
    Tenant t(host, version(1));
    struct Upgrades final : TurnListener {
        Tenant& t;
        std::promise<Status> said;
        explicit Upgrades(Tenant& tenant) : t(tenant) {}
        void done(TurnResult) noexcept override { said.set_value(t.upgrade(version(2)).status); }
    };
    auto listener = std::make_unique<Upgrades>(t);
    auto said = listener->said.get_future();
    std::unique_ptr<TurnListener> given = std::move(listener);
    CHECK_STATUS(host.start(t.spawn(), message(TALLY_READ), given), Status::Ok);
    CHECK_STATUS(said.get(), Status::InvalidArgument);
}

// Actors send to each other and the host calls them, while their tenants are upgraded. No message is lost, counted twice, or
// handled by older code than sent it.
void upgrades_under_load() {
    TenantVmHost host;
    std::atomic<long long> handled_new{0}, handled{0};
    std::vector<std::thread> tenants;
    for (int n = 0; n < 4; ++n)
        tenants.emplace_back([&, n] {
            for (int round = 0; round < 12; ++round) {
                Tenant t(host, version(1), "t" + std::to_string(n));
                std::vector<VmActor> actors;
                for (int i = 0; i < 8; ++i) actors.push_back(t.spawn());
                std::atomic<bool> stop{false};
                std::atomic<long long> sent{0};
                std::thread driver([&] {
                    for (std::uint32_t i = 0; !stop; ++i) {
                        const auto target = static_cast<std::int64_t>(actors[(i * 5 + 3) % 8].guest_ref());
                        const auto r = host.call(actors[i % 8], message(TALLY_SEND_ADD, target, 1 + i % 20)).get();
                        CHECK_STATUS(r.status, Status::Ok);
                        sent += told(r).said;
                    }
                });
                std::this_thread::sleep_for(Ms(1 + round));
                CHECK_STATUS(t.upgrade(version(2)).status, Status::Ok);
                std::this_thread::sleep_for(Ms(2));
                CHECK_STATUS(t.upgrade(version(3)).status, Status::Ok);
                std::this_thread::sleep_for(Ms(2));
                stop = true;
                driver.join();
                long long total = 0;
                for (const VmActor& actor : actors) {
                    const Tally now = t.ask(actor, TALLY_READ);
                    total += now.total;
                    handled_new += now.by_new;
                    CHECK_EQ(now.version, 3);
                    CHECK_EQ(now.from_newer, 0);
                    CHECK_EQ(now.dirty, 0);
                    CHECK_EQ(now.starts, 1);
                }
                CHECK_EQ(total, sent.load());
                handled += total;
                host.kill(t.vm);
                host.wait_closed(t.vm);
            }
        });
    for (auto& tenant : tenants) tenant.join();
    CHECK(handled_new > 0 && handled > handled_new);
    CHECK_EQ(host.stats().wild_accesses, 0);
    std::printf("  %lld messages, %lld of them by newer code\n", handled.load(), handled_new.load());
}

struct Case { const char* name; void (*run)(); };
#define CASE(name) {#name, name}
const Case cases[] = {
    CASE(actors_go_on_with_the_new_code), CASE(a_restart_right_after_the_switch_loses_nothing),
    CASE(waiting_mail_goes_to_the_new_code_in_order), CASE(an_impatient_upgrade_changes_nothing), CASE(other_tenants_do_not_wait),
    CASE(what_does_not_fit_is_refused), CASE(the_last_kind_can_go),
    CASE(old_mail_finishes_on_the_old_code), CASE(a_guest_sends_only_what_both_versions_take),
    CASE(old_mail_that_takes_too_long_keeps_the_old_code), CASE(an_actor_that_ends_over_its_old_mail),
    CASE(a_tenant_can_end_over_its_old_mail), CASE(a_changed_reply_and_a_service), CASE(changed_messages_under_load),
    CASE(a_block_rewrites_the_state), CASE(fields_are_carried_by_name), CASE(a_rewrite_that_fails_changes_nothing),
    CASE(a_rewrite_cannot_act), CASE(a_slow_rewrite_ends_with_the_patience), CASE(a_tenant_can_end_while_states_are_rewritten),
    CASE(a_rewrite_stays_in_the_memory_of_the_tenant), CASE(rewrites_under_load),
    CASE(memory_of_another_size), CASE(parallel_turns_switch_together),
    CASE(main_stays_on_its_code_and_keeps_it_loaded), CASE(services_stay_who_they_are), CASE(a_tenant_can_end_while_an_upgrade_waits),
    CASE(a_listener_cannot_upgrade), CASE(upgrades_under_load)};
} // namespace

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    libraries.assign(argv + 1, argv + 4);
    int ran = 0;
    for (const Case& c : cases) {
        if (argc > 4 && std::strcmp(argv[4], c.name) != 0) continue;
        std::printf("[ RUN  ] %s\n", c.name);
        std::fflush(stdout);
        const int before = failures;
        const auto start = std::chrono::steady_clock::now();
        c.run();
        const long long ms = std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - start).count();
        std::printf("[ %s ] %s (%lldms)\n", failures == before ? " OK " : "FAIL", c.name, ms);
        std::fflush(stdout);
        ++ran;
    }
    std::printf("%d cases, %d checks failed\n", ran, failures.load());
    return ran == 0 || failures != 0;
}
