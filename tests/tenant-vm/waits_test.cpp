// Receives that wait for a service of the host: how a guest reaches the service, and what the host does for them.
// Run one case by name: tenant_vm_waits_test [case]
#include "oreslang/runtime/TenantVm.hpp"
#include "waits_guest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

using namespace oreslang::runtime::vm;
using Bytes = std::vector<std::uint8_t>;
using Ms = std::chrono::milliseconds;

namespace {
int failures = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "  FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)
#define CHECK_EQ(a, b) do { const long long va = static_cast<long long>(a), vb = static_cast<long long>(b); \
    if (va != vb) { std::fprintf(stderr, "  FAIL line %d: %s is %lld, want %lld\n", __LINE__, #a, va, vb); ++failures; } } while (0)
#define CHECK_STATUS(actual, want) do { const Status va = (actual); \
    if (va != (want)) { std::fprintf(stderr, "  FAIL line %d: got %s, want %s\n", __LINE__, to_string(va), to_string(want)); ++failures; } } while (0)

Bytes message(std::int64_t what, std::int64_t a = 0, std::int64_t b = 0) {
    const std::int64_t words[] = {what, a, b};
    Bytes out(sizeof words);
    std::memcpy(out.data(), words, sizeof words);
    return out;
}

// The guest's contract with something else in one place.
struct Contract {
    std::vector<AttoVmKindContract> kinds{waits_contract.kinds, waits_contract.kinds + waits_contract.kind_count};
    AttoVmGuestContract contract = waits_contract;
    explicit Contract(std::uint32_t waits_at, std::uint32_t kind = KIND_ASKER) {
        kinds[kind].waits_at = waits_at;
        contract.kinds = kinds.data();
    }
};

struct Tenant {
    TenantVmHost host;
    ServiceQueue queue;
    VmHandle vm;
    explicit Tenant(const AttoVmGuestContract* contract = &waits_contract, std::uint32_t mailbox = 64) {
        VmSpec spec;
        spec.tenant_id = "t";
        spec.module = &waits_module;
        spec.contract = contract;
        spec.limits.turn_deadline_ms = 5000;
        spec.limits.restart_backoff_ms = 0;
        spec.limits.mailbox_capacity = mailbox;
        auto opened = host.open(std::move(spec));
        CHECK_STATUS(opened.status, Status::Ok);
        vm = opened.handle;
    }
    ~Tenant() { host.kill(vm); }
    VmActor asker() {
        auto made = host.spawn_actor(vm, KIND_ASKER);
        CHECK_STATUS(made.status, Status::Ok);
        return made.actor;
    }
    VmActor service(std::uint64_t token = 1, std::uint32_t kind = KIND_FILES) {
        auto made = host.spawn_service(vm, kind, queue, token);
        CHECK_STATUS(made.status, Status::Ok);
        return made.actor;
    }
    Waiter tell(const VmActor& actor, std::int64_t what, std::int64_t a = 0, std::int64_t b = 0) {
        const TurnResult result = host.call(actor, message(what, a, b)).get();
        CHECK_STATUS(result.status, Status::Ok);
        Waiter now{-1, -1, -99};
        if (result.payload.size() == sizeof now) std::memcpy(&now, result.payload.data(), sizeof now);
        return now;
    }
    // The next request, which has to be this one.
    ServiceMail take(std::int64_t what, std::int64_t number, std::uint64_t token = 1) {
        ServiceMail mail;
        CHECK(queue.take(mail));
        std::int64_t words[3] = {-1, -1, -1};
        CHECK_EQ(mail.payload.size(), sizeof words);
        std::memcpy(words, mail.payload.data(), std::min(mail.payload.size(), sizeof words));
        CHECK_EQ(words[0], what);
        CHECK_EQ(words[2], number);
        CHECK_EQ(mail.token, token);
        return mail;
    }
    std::size_t live() const { return host.snapshot(vm).live_actors; }
    void until_live(std::size_t count) {
        for (int i = 0; i < 20000 && live() != count; ++i) std::this_thread::sleep_for(Ms(1));
        CHECK_EQ(live(), count);
    }
};

void a_service_is_found_by_its_kind() {
    Tenant t;
    const VmActor a = t.asker();
    CHECK_EQ(t.tell(a, WAITS_ASK, KIND_FILES, 1).said, 0); // not started yet
    const VmActor first = t.service(1);
    CHECK_EQ(t.tell(a, WAITS_ASK, KIND_FILES, 2).said, 1);
    {
        ServiceMail mail = t.take(WAITS_ASKED, 2);
        CHECK_EQ(mail.sender.ref(), a.ref());
        CHECK_EQ(mail.sender_kind, KIND_ASKER);
        CHECK_STATUS(mail.answer(message(WAITS_ANSWER, 0, 20)), Status::Ok);
    }
    t.take(WAITS_ENDED, 20);
    CHECK_EQ(t.tell(a, WAITS_READ).sum, 20);
    // Neither an ordinary actor's kind nor a number that is no kind.
    for (const std::int64_t other : {static_cast<std::int64_t>(KIND_ASKER), static_cast<std::int64_t>(KIND_OTHER), std::int64_t{WAITS_KINDS},
                                     std::int64_t{1000}, std::int64_t{1} << 32, std::int64_t{1} << 40})
        CHECK_EQ(t.tell(a, WAITS_ASK, other, 3).said, 0);
    // The last one started is the one.
    const VmActor second = t.service(2);
    CHECK_EQ(t.tell(a, WAITS_ASK, KIND_FILES, 4).said, 1);
    CHECK_STATUS(t.take(WAITS_ASKED, 4, 2).answer(message(WAITS_ANSWER)), Status::Ok);
    t.take(WAITS_ENDED, 20, 2);
    CHECK_STATUS(t.host.stop_actor(second), Status::Ok);
    t.until_live(2);
    CHECK_EQ(t.tell(a, WAITS_ASK, KIND_FILES, 5).said, 0);
    CHECK_EQ(t.tell(a, WAITS_READ).waits, 0);
}

void a_service_says_what_it_does_not_take() {
    Tenant t(&waits_contract, 2);
    const VmActor a = t.asker(), files = t.service();
    CHECK_EQ(t.tell(a, WAITS_ASK_LARGE, KIND_FILES, 1 << 30).said, -1); // more than a message may have
    CHECK_EQ(t.tell(a, WAITS_ASK_LARGE, KIND_OTHER, 1 << 30).said, 0);
    CHECK_EQ(t.tell(a, WAITS_ASK, KIND_FILES, 1).said, 1);
    CHECK_EQ(t.tell(a, WAITS_ASK, KIND_FILES, 2).said, 1);
    CHECK_EQ(t.tell(a, WAITS_ASK, KIND_FILES, 3).said, -1); // its mailbox is full
    for (const int number : {1, 2}) CHECK_STATUS(t.take(WAITS_ASKED, number).answer(message(WAITS_ANSWER, 0, number)), Status::Ok);
    t.take(WAITS_ENDED, 3);
}

void an_actor_that_is_stopped_gets_its_answers() {
    Tenant t;
    const VmActor a = t.asker(), files = t.service();
    t.tell(a, WAITS_ASK, KIND_FILES, 1);
    t.tell(a, WAITS_ASK, KIND_FILES, 2);
    ServiceMail one = t.take(WAITS_ASKED, 1), two = t.take(WAITS_ASKED, 2);
    CHECK_STATUS(t.host.stop_actor(a), Status::Ok);
    CHECK_STATUS(t.host.call(a, message(WAITS_READ)).get().status, Status::ActorStopping); // nothing new
    CHECK_EQ(t.live(), 2);
    CHECK_STATUS(two.answer(message(WAITS_ANSWER, 0, 200)), Status::Ok);
    std::this_thread::sleep_for(Ms(20));
    CHECK_EQ(t.live(), 2); // one still waits
    CHECK_STATUS(one.answer(message(WAITS_ANSWER, 0, 100)), Status::Ok);
    t.take(WAITS_ENDED, 300);
    t.until_live(1);
    // Without any that wait it ends at once, and then an answer has nobody to go to.
    const VmActor b = t.asker();
    t.tell(b, WAITS_ASK, KIND_FILES, 3);
    t.tell(b, WAITS_CLAIM, 0);
    ServiceMail late = t.take(WAITS_ASKED, 3);
    CHECK_STATUS(t.host.stop_actor(b), Status::Ok);
    t.until_live(1);
    CHECK_STATUS(late.answer(message(WAITS_ANSWER)), Status::UnknownActor);
}

void nothing_waits_after_a_restart() {
    Tenant t;
    const VmActor a = t.asker(), files = t.service();
    t.tell(a, WAITS_ASK, KIND_FILES, 1);
    CHECK_STATUS(t.host.call(a, message(WAITS_TRAP)).get().status, Status::ActorRestarted);
    CHECK_STATUS(t.host.stop_actor(a), Status::Ok);
    t.until_live(1);
    CHECK_STATUS(t.take(WAITS_ASKED, 1).answer(message(WAITS_ANSWER)), Status::UnknownActor);
    // Also when it fails after it was stopped.
    const VmActor b = t.asker();
    t.tell(b, WAITS_ASK, KIND_FILES, 2);
    t.tell(b, WAITS_ASK, KIND_FILES, 3);
    ServiceMail two = t.take(WAITS_ASKED, 2), three = t.take(WAITS_ASKED, 3);
    CHECK_STATUS(t.host.stop_actor(b), Status::Ok);
    CHECK_STATUS(two.answer(message(WAITS_TRAP)), Status::Ok);
    t.until_live(1);
}

// The number is the guest's word. A wrong one costs only its own tenant.
void a_guest_that_always_waits_harms_only_itself() {
    Tenant t;
    const VmActor a = t.asker();
    t.tell(a, WAITS_CLAIM, 65535);
    CHECK_STATUS(t.host.stop_actor(a), Status::Ok);
    std::this_thread::sleep_for(Ms(20));
    CHECK_EQ(t.live(), 1);
    CHECK_STATUS(t.host.kill(t.vm), Status::Ok);
    t.host.wait_closed(t.vm); // which it does not hold up
}

void a_wrong_place_is_not_read() {
    for (const auto& [at, kind] : std::vector<std::pair<std::uint32_t, std::uint32_t>>{
             {3, KIND_ASKER}, {54, KIND_ASKER}, {1 << 20, KIND_ASKER}, {0xfffffffeu, KIND_ASKER}, {4, KIND_FILES}}) {
        const Contract wrong(at, kind);
        Tenant t(&wrong.contract);
        const VmActor a = t.asker();
        t.tell(a, WAITS_CLAIM, 1);
        CHECK_STATUS(t.host.upgrade(t.vm, {&waits_module, nullptr, &waits_contract}, Ms(20000)).status, Status::NoContract);
        CHECK_STATUS(t.host.stop_actor(a), Status::Ok);
        t.until_live(0);
    }
}

void an_upgrade_brings_the_place() {
    const Contract none(0);
    Tenant t(&none.contract);
    const VmActor a = t.asker(), files = t.service();
    CHECK_STATUS(t.host.upgrade(t.vm, {&waits_module, nullptr, &waits_contract}, Ms(20000)).status, Status::Ok);
    t.tell(a, WAITS_ASK, KIND_FILES, 1);
    CHECK_STATUS(t.host.stop_actor(a), Status::Ok);
    std::this_thread::sleep_for(Ms(20));
    CHECK_EQ(t.live(), 2);
    CHECK_STATUS(t.take(WAITS_ASKED, 1).answer(message(WAITS_ANSWER, 0, 7)), Status::Ok);
    t.take(WAITS_ENDED, 7);
    t.until_live(1);
}

// An upgrade in a thread of its own, since it blocks until the last answer is there.
struct Upgrade {
    std::future<VmUpgradeResult> result;
    Upgrade(Tenant& t, const AttoVmGuestContract* next, Ms patience = Ms(20000))
        : result(std::async(std::launch::async, [&t, next, patience] { return t.host.upgrade(t.vm, {&waits_module, nullptr, next}, patience); })) {
        std::this_thread::sleep_for(Ms(30));
    }
    bool done() { return result.wait_for(Ms(0)) == std::future_status::ready; }
};

void an_upgrade_waits_for_the_answers() {
    Tenant t;
    const VmActor a = t.asker(), b = t.asker(), files = t.service();
    t.tell(a, WAITS_ASK, KIND_FILES, 1);
    t.tell(a, WAITS_ASK, KIND_FILES, 2);
    ServiceMail one = t.take(WAITS_ASKED, 1), two = t.take(WAITS_ASKED, 2);
    Upgrade upgrade(t, &waits_contract);
    CHECK(!upgrade.done());
    // These are for the new code. The answers come after them and go first.
    auto read = t.host.call(a, message(WAITS_READ)), other = t.host.call(b, message(WAITS_READ));
    CHECK_STATUS(one.answer(message(WAITS_ANSWER, 0, 10)), Status::Ok);
    std::this_thread::sleep_for(Ms(30));
    CHECK(!upgrade.done()); // one still waits
    CHECK(read.wait_for(Ms(0)) != std::future_status::ready);
    CHECK(other.wait_for(Ms(0)) != std::future_status::ready);
    CHECK_STATUS(two.answer(message(WAITS_ANSWER, 0, 20)), Status::Ok);
    t.take(WAITS_ENDED, 30);
    const VmUpgradeResult result = upgrade.result.get();
    CHECK_STATUS(result.status, Status::Ok);
    CHECK_EQ(result.switched, 2);
    Waiter now{-1, -1, -1};
    const TurnResult turn = read.get();
    CHECK_STATUS(turn.status, Status::Ok);
    if (turn.payload.size() == sizeof now) std::memcpy(&now, turn.payload.data(), sizeof now);
    CHECK_EQ(now.waits, 0);
    CHECK_EQ(now.sum, 30);
    CHECK_STATUS(other.get().status, Status::Ok);
}

// The old code keeps what waits, and the next try can succeed.
void an_upgrade_gives_up_when_no_answer_comes() {
    Tenant t;
    const VmActor a = t.asker(), files = t.service();
    t.tell(a, WAITS_ASK, KIND_FILES, 1);
    ServiceMail one = t.take(WAITS_ASKED, 1);
    CHECK_STATUS(t.host.upgrade(t.vm, {&waits_module, nullptr, &waits_contract}, Ms(50)).status, Status::Busy);
    CHECK_EQ(t.tell(a, WAITS_READ).waits, 1);
    CHECK_STATUS(one.answer(message(WAITS_ANSWER, 0, 5)), Status::Ok);
    t.take(WAITS_ENDED, 5);
    CHECK_STATUS(t.host.upgrade(t.vm, {&waits_module, nullptr, &waits_contract}, Ms(20000)).status, Status::Ok);
    // A guest that says it always waits is never upgraded, and goes on.
    t.tell(a, WAITS_CLAIM, 65535);
    CHECK_STATUS(t.host.upgrade(t.vm, {&waits_module, nullptr, &waits_contract}, Ms(50)).status, Status::Busy);
    CHECK_EQ(t.tell(a, WAITS_READ).sum, 5);
}

// Messages by their first eight bytes. The lists have to be in ascending order.
struct Takes {
    std::vector<std::uint8_t> asker, service;
    Contract with{WAITS_AT};
    explicit Takes(const std::vector<std::int64_t>& takes) {
        list(KIND_ASKER, asker, takes);
        list(KIND_FILES, service, {WAITS_ASKED, WAITS_ENDED});
    }
    void list(std::uint32_t kind, std::vector<std::uint8_t>& out, const std::vector<std::int64_t>& takes) {
        for (const std::int64_t what : takes) {
            const std::size_t at = out.size();
            out.resize(at + sizeof what + ATTO_VM_MESSAGE_DIGEST_BYTES, 7);
            std::memcpy(out.data() + at, &what, sizeof what);
        }
        with.kinds[kind].messages = out.data();
        with.kinds[kind].message_count = static_cast<std::uint32_t>(takes.size());
    }
};

// What the next version takes does not matter for an answer that the old one waits for.
void an_answer_that_the_next_version_does_not_take() {
    const Takes had({WAITS_ASK, WAITS_ANSWER, WAITS_READ}), has({WAITS_READ});
    Tenant t(&had.with.contract);
    const VmActor a = t.asker(), files = t.service();
    t.tell(a, WAITS_ASK, KIND_FILES, 1);
    t.tell(a, WAITS_ASK, KIND_FILES, 2);
    ServiceMail one = t.take(WAITS_ASKED, 1), two = t.take(WAITS_ASKED, 2);
    Upgrade upgrade(t, &has.with.contract);
    CHECK(!upgrade.done());
    CHECK_STATUS(t.host.call(a, message(WAITS_ASK, KIND_FILES, 3)).get().status, Status::InterfaceChanged);
    CHECK_STATUS(one.answer(message(WAITS_ANSWER, 0, 1)), Status::Ok);
    CHECK_STATUS(two.answer(message(WAITS_ANSWER, 0, 2)), Status::Ok);
    t.take(WAITS_ENDED, 3);
    CHECK_STATUS(upgrade.result.get().status, Status::Ok);
    CHECK_EQ(t.tell(a, WAITS_READ).sum, 3);
    CHECK_STATUS(t.host.call(a, message(WAITS_ANSWER)).get().status, Status::InterfaceChanged);
}

void a_restart_ends_what_an_upgrade_waits_for() {
    Tenant t;
    const VmActor a = t.asker(), b = t.asker(), files = t.service();
    t.tell(a, WAITS_ASK, KIND_FILES, 1);
    t.tell(a, WAITS_ASK, KIND_FILES, 2);
    t.tell(b, WAITS_ASK, KIND_FILES, 3);
    ServiceMail one = t.take(WAITS_ASKED, 1), two = t.take(WAITS_ASKED, 2), three = t.take(WAITS_ASKED, 3);
    Upgrade upgrade(t, &waits_contract);
    CHECK_STATUS(one.answer(message(WAITS_TRAP)), Status::Ok);
    std::this_thread::sleep_for(Ms(30));
    CHECK(!upgrade.done()); // the other actor
    CHECK_STATUS(t.host.stop_actor(b), Status::Ok); // it still gets its answer, and then it is gone
    CHECK_STATUS(three.answer(message(WAITS_ANSWER, 0, 3)), Status::Ok);
    t.take(WAITS_ENDED, 3);
    const VmUpgradeResult result = upgrade.result.get();
    CHECK_STATUS(result.status, Status::Ok);
    CHECK_EQ(result.switched, 1);
}

void a_kill_ends_an_upgrade_that_waits() {
    Tenant t;
    const VmActor a = t.asker(), files = t.service();
    t.tell(a, WAITS_ASK, KIND_FILES, 1);
    Upgrade upgrade(t, &waits_contract);
    CHECK_STATUS(t.host.kill(t.vm), Status::Ok);
    CHECK_STATUS(upgrade.result.get().status, Status::NotRunning);
}

void upgrades_while_answers_come() {
    Tenant t;
    const VmActor files = t.service();
    std::vector<VmActor> actors;
    for (int i = 0; i < 8; ++i) actors.push_back(t.asker());
    std::thread worker([&] {
        ServiceMail mail;
        for (int i = 0; t.queue.take(mail); ++i) {
            std::int64_t words[3];
            std::memcpy(words, mail.payload.data(), sizeof words);
            if (i % 7 == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
            if (words[0] == WAITS_ASKED) CHECK_STATUS(mail.answer(message(WAITS_ANSWER, 0, words[2])), Status::Ok);
            else mail.finish();
        }
    });
    std::atomic<bool> stop{false};
    std::atomic<int> upgraded{0};
    std::thread operator_thread([&] {
        while (!stop) {
            const Status status = t.host.upgrade(t.vm, {&waits_module, nullptr, &waits_contract}, Ms(20000)).status;
            CHECK_STATUS(status, Status::Ok);
            upgraded += status == Status::Ok;
        }
    });
    constexpr int rounds = 300;
    for (int round = 0; round < rounds; ++round)
        for (const VmActor& a : actors) {
            std::int64_t said = t.tell(a, WAITS_ASK, KIND_FILES, 1).said;
            for (int i = 0; i < 20000 && said == -1; ++i) { // the service has fallen behind, and its mailbox is full
                std::this_thread::sleep_for(Ms(1));
                said = t.tell(a, WAITS_ASK, KIND_FILES, 1).said;
            }
            CHECK_EQ(said, 1);
        }
    for (const VmActor& a : actors) {
        Waiter now{};
        for (int i = 0; i < 20000; ++i) {
            now = t.tell(a, WAITS_READ);
            if (now.waits == 0) break;
            std::this_thread::sleep_for(Ms(1));
        }
        CHECK_EQ(now.waits, 0);
        CHECK_EQ(now.sum, rounds); // no answer was lost, and none came twice
    }
    stop = true;
    operator_thread.join();
    CHECK(upgraded > 0);
    t.queue.close();
    worker.join();
}

void many_actors_stop_while_answers_come() {
    Tenant t;
    const VmActor files = t.service();
    std::thread worker([&] {
        ServiceMail mail;
        while (t.queue.take(mail)) {
            std::int64_t words[3];
            std::memcpy(words, mail.payload.data(), sizeof words);
            if (words[0] == WAITS_ASKED) CHECK_STATUS(mail.answer(message(WAITS_ANSWER, 0, words[2])), Status::Ok);
            else mail.finish();
        }
    });
    for (int round = 0; round < 300; ++round) {
        const VmActor a = t.asker();
        for (int i = 0; i < 1 + round % 4; ++i) t.tell(a, WAITS_ASK, KIND_FILES, 1);
        CHECK_STATUS(t.host.stop_actor(a), Status::Ok);
    }
    t.until_live(1);
    t.queue.close();
    worker.join();
}
} // namespace

int main(int argc, char** argv) {
    alarm(100); // a request that never comes would block forever
    const struct { const char* name; void (*run)(); } cases[] = {
        {"a_service_is_found_by_its_kind", a_service_is_found_by_its_kind},
        {"a_service_says_what_it_does_not_take", a_service_says_what_it_does_not_take},
        {"an_actor_that_is_stopped_gets_its_answers", an_actor_that_is_stopped_gets_its_answers},
        {"nothing_waits_after_a_restart", nothing_waits_after_a_restart},
        {"a_guest_that_always_waits_harms_only_itself", a_guest_that_always_waits_harms_only_itself},
        {"a_wrong_place_is_not_read", a_wrong_place_is_not_read},
        {"an_upgrade_brings_the_place", an_upgrade_brings_the_place},
        {"an_upgrade_waits_for_the_answers", an_upgrade_waits_for_the_answers},
        {"an_upgrade_gives_up_when_no_answer_comes", an_upgrade_gives_up_when_no_answer_comes},
        {"an_answer_that_the_next_version_does_not_take", an_answer_that_the_next_version_does_not_take},
        {"a_restart_ends_what_an_upgrade_waits_for", a_restart_ends_what_an_upgrade_waits_for},
        {"a_kill_ends_an_upgrade_that_waits", a_kill_ends_an_upgrade_that_waits},
        {"upgrades_while_answers_come", upgrades_while_answers_come},
        {"many_actors_stop_while_answers_come", many_actors_stop_while_answers_come},
    };
    int ran = 0;
    for (const auto& test : cases) {
        if (argc > 1 && std::string(argv[1]) != test.name) continue;
        std::printf("%s\n", test.name);
        std::fflush(stdout);
        test.run();
        ++ran;
    }
    std::printf("%d cases, %d failures\n", ran, failures);
    return failures || !ran;
}
