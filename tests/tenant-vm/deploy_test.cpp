// `atto deploy` for tenants, through the C API and a real socket. This test is the operator, a host with two threads, and the
// tenants' customers, who never stop sending.
#include "oreslang/runtime/TenantVmCApi.h"
#include "oreslang/runtime/TenantVmGuestLoader.hpp"
#include "upgrade_guest.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                              \
        }                                                                               \
    } while (0)

enum { GOOD = 1, BETTER, LARGER, FAILING, OTHER_STATE, NEW_ACTOR };
std::vector<std::string> libraries; // version n is at n - 1
std::string directory;              // private to this test

std::string digest_of(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(in), {}};
    return oreslang::runtime::vm::sha256_hex(bytes.data(), bytes.size());
}
OresVmCGuest* load(int version) {
    OresVmCGuest* guest = ores_vm_c_guest_load(libraries[version - 1].c_str(), digest_of(libraries[version - 1]).c_str());
    CHECK(guest);
    return guest;
}

using Fields = std::map<std::string, std::string>;

// One tenant: its actor and its program, as a host keeps them.
struct Tenant {
    OresVmCHost* host;
    OresVmCVm* vm;
    OresVmCActor* actor;
    std::int64_t added = 0;
    std::uint64_t failed = 0;

    bool add() { // false if its code failed
        const std::int64_t message[] = {TALLY_ADD, 1, 0};
        Tally reply{};
        std::uint32_t length = 0;
        const std::int32_t status = ores_vm_c_call(host, actor, reinterpret_cast<const std::uint8_t*>(message), sizeof message,
                                                   reinterpret_cast<std::uint8_t*>(&reply), sizeof reply, &length);
        if (status == ORES_VM_C_ACTOR_RESTARTED) { ++failed; return false; }
        CHECK(status == ORES_VM_C_OK);
        ++added;
        CHECK(reply.total == added); // nothing that it was told is lost, and nothing counts twice
        return true;
    }
    int version() {
        const std::int64_t message[] = {TALLY_READ, 0, 0};
        Tally reply{};
        std::uint32_t length = 0;
        CHECK(ores_vm_c_call(host, actor, reinterpret_cast<const std::uint8_t*>(message), sizeof message,
                             reinterpret_cast<std::uint8_t*>(&reply), sizeof reply, &length) == ORES_VM_C_OK);
        return static_cast<int>(reply.version);
    }
};

// A process that offers one program.
struct Process {
    OresVmCHost* host = ores_vm_c_host_new(4, 200);
    AttoVmCDeploy* deploy = nullptr;
    std::string socket, warning;
    std::vector<std::unique_ptr<Tenant>> tenants;
    std::atomic<bool> stop{false};
    std::atomic<std::uint32_t> patience_ms{50}; // of each poll
    std::thread poller;

    explicit Process(const char* name, int version = GOOD, const char* store = nullptr, const char* build = nullptr) : socket(directory + "/" + name) {
        char why[300];
        std::int32_t status = -1;
        const AttoVmCDeployOptions options{socket.c_str(), nullptr, store, build};
        deploy = atto_vm_c_deploy_new(host, &options, &status, why, sizeof why);
        CHECK(deploy && status == ORES_VM_C_OK);
        OresVmCGuest* guest = load(version);
        CHECK(atto_vm_c_deploy_offer(deploy, "shop", guest, why, sizeof why) == ORES_VM_C_OK);
        warning = why;
        CHECK(atto_vm_c_deploy_offer(deploy, "shop", guest, why, sizeof why) == ORES_VM_C_INVALID_ARGUMENT && *why);
        CHECK(atto_vm_c_deploy_offer(deploy, "no spaces", guest, why, sizeof why) == ORES_VM_C_INVALID_ARGUMENT && *why);
        ores_vm_c_guest_free(guest);
        poller = std::thread([this] { while (!stop) CHECK(atto_vm_c_deploy_poll(deploy, patience_ms) >= 0); });
    }
    ~Process() {
        stop = true;
        poller.join();
        atto_vm_c_deploy_free(deploy);
        for (const auto& tenant : tenants) {
            (void)tenant->version(); // it goes on without the deploy
            ores_vm_c_actor_free(tenant->actor);
            ores_vm_c_vm_free(tenant->vm);
        }
        ores_vm_c_host_free(host);
        CHECK(access(socket.c_str(), F_OK) != 0);
    }
    Tenant& open(const std::string& name, std::uint64_t heap_bytes = 0) {
        AttoVmCOpenOptions options;
        atto_vm_c_default_open_options(&options);
        options.actor_stack_bytes = 1u << 20; // the new version runs under it too
        OresVmCLimits& limits = options.limits;
        limits.turn_deadline_ms = 700;
        limits.restart_budget = 1000;
        limits.restart_backoff_ms = 0;
        if (heap_bytes) limits.heap_bytes = heap_bytes;
        std::int32_t status = -1;
        OresVmCVm* vm = atto_vm_c_deploy_open_with(deploy, "shop", name.c_str(), &options, &status);
        CHECK(vm && status == ORES_VM_C_OK);
        OresVmCActor* actor = ores_vm_c_spawn(host, vm, KIND_TALLY, &status);
        CHECK(actor);
        tenants.push_back(std::make_unique<Tenant>(Tenant{host, vm, actor}));
        return *tenants.back();
    }
    // One whose memory is all in use.
    Tenant& open_full(const std::string& name) {
        Tenant& tenant = open(name, std::uint64_t{1} << 20);
        std::int32_t status = ORES_VM_C_OK;
        while (OresVmCActor* more = ores_vm_c_spawn(host, tenant.vm, KIND_TALLY, &status)) ores_vm_c_actor_free(more);
        CHECK(status == ORES_VM_C_HEAP_BUDGET);
        return tenant;
    }
    void end(Tenant& tenant) {
        ores_vm_c_kill(host, tenant.vm);
        ores_vm_c_actor_free(tenant.actor);
        ores_vm_c_vm_free(tenant.vm);
        for (auto at = tenants.begin(); at != tenants.end(); ++at)
            if (at->get() == &tenant) { tenants.erase(at); return; }
    }
    void open_many(int count) {
        for (int i = 0; i < count; ++i) open("customer-" + std::to_string(i)).add();
    }
    void add_to_all() { for (const auto& tenant : tenants) (void)tenant->add(); }
    int on(int version) {
        int out = 0;
        for (const auto& tenant : tenants) out += tenant->version() == version;
        return out;
    }

    // ---- the operator
    Fields ask(const std::string& request) {
        const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        CHECK(fd >= 0 && socket.size() < sizeof address.sun_path);
        std::memcpy(address.sun_path, socket.c_str(), socket.size());
        CHECK(connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0);
        const std::string line = "atto-deploy-control/1\t" + request + "\n";
        CHECK(write(fd, line.data(), line.size()) == static_cast<ssize_t>(line.size()));
        std::string text;
        char part[512];
        for (ssize_t n; (n = read(fd, part, sizeof part)) > 0;) text.append(part, static_cast<std::size_t>(n));
        close(fd);
        CHECK(text.size() > 4 && text.compare(text.size() - 4, 4, "end\n") == 0);
        Fields out;
        for (std::size_t at = 0, end; (end = text.find('\n', at)) != std::string::npos; at = end + 1) {
            const std::string each = text.substr(at, end - at);
            const std::size_t tab = each.find('\t');
            if (at == 0) out["status"] = each.substr(each.rfind('\t') + 1);
            else if (each != "end") { CHECK(tab != std::string::npos); out[each.substr(0, tab)] = each.substr(tab + 1); }
        }
        return out;
    }
    Fields inspect() { return ask("inspect"); }
    Fields change(const std::string& verb, const std::string& rest = "") {
        std::string id = ask("issue\tshop")["operation"];
        id[id.find(':')] = '\t';
        last = id;
        const std::string epoch = verb == "canary-cancel" ? "" : "\t" + inspect()["epoch"];
        return ask(verb + "\tshop\t" + id + epoch + rest);
    }
    std::string last; // the number of the last change
    Fields stage(int version, const std::string& more = "") {
        return change("stage", "\t" + digest_of(libraries[version - 1]) + "\t" + libraries[version - 1] + more);
    }
    // Until an automatic canary has ended, while the customers go on.
    Fields follow(const std::function<void()>& meanwhile) {
        for (;;) {
            Fields now = inspect();
            if (now["canary"] != "running" && now["canary"] != "rolling-back") return now;
            meanwhile();
        }
    }
};

void by_hand() {
    Process process("hand");
    process.open_many(60);
    Fields now = process.inspect();
    CHECK(now["cohort"] == "shop" && now["member_kind"] == "tenant" && now["members"] == "60" && now["stable"] == "host");
    CHECK(now.count("arguments") == 0);

    CHECK(process.stage(BETTER)["status"] == "OK" && process.on(GOOD) == 60);
    Fields moved = process.change("traffic", "\t3000");
    const int some = process.on(BETTER);
    CHECK(moved["status"] == "OK" && some > 5 && some < 35 && moved["moved_to_candidate"] == std::to_string(some));
    CHECK(moved["on_candidate"] == std::to_string(some) && moved["members"] == "60");
    // Nobody is moved twice, and who tries the version does not depend on when it was opened.
    process.add_to_all();
    for (int i = 60; i < 120; ++i) process.open("customer-" + std::to_string(i));
    const int more = process.on(BETTER);
    CHECK(more > some && more < 65);
    std::vector<int> ran;
    for (const auto& tenant : process.tenants) ran.push_back(tenant->version());
    CHECK(process.change("traffic", "\t0")["moved_to_stable"] == std::to_string(more) && process.on(GOOD) == 120);
    CHECK(process.change("traffic", "\t3000")["on_candidate"] == std::to_string(more));
    for (std::size_t i = 0; i < ran.size(); ++i) CHECK(process.tenants[i]->version() == ran[i]);

    Fields early = process.change("promote");
    CHECK(early["status"] == "BUSY" && early["reason"] == "the version does not have all traffic" && early["ran"] == "1");
    CHECK(process.ask("receipt\tshop\t" + process.last).at("reason") == early["reason"]); // also after a lost reply
    CHECK(process.change("abort")["status"] == "BUSY");
    Fields restore = process.change("restore", "\t1000");
    CHECK(restore["status"] == "INVALID_ARGUMENT" && restore["reason"] == "a tenant keeps no state from before an upgrade" && process.on(BETTER) == more);
    CHECK(process.change("traffic", "\t10000")["on_candidate"] == "120" && process.on(BETTER) == 120);
    CHECK(process.change("promote")["status"] == "OK");
    now = process.inspect();
    CHECK(now["stable"] == digest_of(libraries[BETTER - 1]) && now["candidate"] == "none" && now["images"] == "1");
    CHECK(process.open("later").version() == BETTER);
    process.add_to_all();

    // Another one, and back. The promoted version stays.
    CHECK(process.stage(LARGER)["status"] == "OK");
    CHECK(process.change("traffic", "\t10000")["status"] == "OK" && process.on(LARGER) == 121);
    process.add_to_all();
    CHECK(process.change("traffic", "\t0")["status"] == "OK" && process.on(BETTER) == 121);
    CHECK(process.change("abort")["status"] == "OK" && process.inspect()["images"] == "1");
    process.add_to_all();
}

void refusals() {
    Process process("refuse");
    process.open_many(3);
    Fields got = process.stage(BETTER, "\targument:1");
    CHECK(got["status"] == "INVALID_ARGUMENT" && got["reason"].find("by their name") != std::string::npos);
    got = process.stage(BETTER, "\tdrain:cancel");
    CHECK(got["status"] == "INVALID_ARGUMENT" && got["reason"].find("not for tenants") != std::string::npos);
    // A signature that nobody can check is not passed over.
    got = process.stage(BETTER, "\tsignature:" + std::string(128, '1'));
    CHECK(got["status"] == "INVALID_ARGUMENT" && got["ran"] == "0" && got["error"].find("no keys are trusted here") == 0);
    CHECK(process.inspect()["trusted_keys"] == "0");
    got = process.stage(OTHER_STATE);
    CHECK(got["status"] == "INCOMPATIBLE" && got["reason"] == "the actor with the number 0 keeps its state in another form, and no upgrade or downgrade block leads there");
    // A stale epoch, which the endpoint refuses itself: not the reason of the one before.
    std::string id = process.ask("issue\tshop")["operation"];
    id[id.find(':')] = '\t';
    got = process.ask("stage\tshop\t" + id + "\t999\t" + digest_of(libraries[1]) + "\t" + libraries[1]);
    CHECK(got["status"] == "STALE_EPOCH" && got["ran"] == "0" && got.count("reason") == 0);
    got = process.change("stage", "\t" + std::string(64, '0') + "\t" + libraries[1]);
    CHECK(got["status"] == "INVALID_ARTIFACT" && got["reason"] == "guest library does not match its digest" && got["ran"] == "0");
    got = process.change("promote");
    CHECK(got["status"] == "NO_CANDIDATE" && got.count("reason") == 0); // not the one before
    CHECK(process.inspect()["images"] == "0" && process.on(GOOD) == 3);
    std::int32_t status = 0;
    char why[200];
    const AttoVmCDeployOptions both{"/a", "b", nullptr, nullptr}, same{process.socket.c_str(), nullptr, nullptr, nullptr};
    CHECK(!atto_vm_c_deploy_new(process.host, &both, &status, why, sizeof why) && status == ORES_VM_C_INVALID_ARGUMENT && *why);
    CHECK(!atto_vm_c_deploy_new(process.host, &same, &status, why, sizeof why) && status == ORES_VM_C_BUSY && *why);
    OresVmCLimits limits;
    ores_vm_c_default_limits(&limits);
    CHECK(!atto_vm_c_deploy_open(process.deploy, "other", "x", &limits, &status) && status == ORES_VM_C_INVALID_ARGUMENT);
}

// A tenant that is in the middle of a long turn switches when that has ended. Nobody waits for it.
void a_late_tenant() {
    Process process("late");
    process.open_many(10);
    OresVmCQueue* queue = ores_vm_c_queue_new();
    const std::int64_t spin[] = {TALLY_SPIN, 0, 0};
    Tenant& slow = *process.tenants[4];
    OresVmCUsage usage;
    CHECK(ores_vm_c_usage(process.host, slow.vm, &usage) == ORES_VM_C_OK);
    const std::uint64_t turns = usage.turns;
    CHECK(process.stage(BETTER)["status"] == "OK");
    CHECK(ores_vm_c_start(process.host, slow.actor, reinterpret_cast<const std::uint8_t*>(spin), sizeof spin, queue, 1) == ORES_VM_C_OK);
    do CHECK(ores_vm_c_usage(process.host, slow.vm, &usage) == ORES_VM_C_OK); while (usage.turns == turns);
    const Fields moved = process.change("traffic", "\t10000");
    CHECK(moved.at("status") == "OK" && moved.at("members") == "10");
    if (moved.at("on_candidate") == "9") { // else this machine was so slow that the turn has ended
        const Fields early = process.change("promote");
        if (early.at("status") != "OK") CHECK(early.at("status") == "BUSY" && early.at("reason").find("1 tenant has not switched yet") == 0);
    }
    OresVmCTurnEnd end;
    CHECK(ores_vm_c_queue_take(queue, &end, 1) == 1 && end.status == ORES_VM_C_ACTOR_RESTARTED);
    ores_vm_c_turn_end_free(&end);
    while (process.inspect()["on_candidate"] != "10" && process.inspect()["candidate"] != "none") std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(process.on(BETTER) == 10);
    if (process.inspect()["candidate"] != "none") CHECK(process.change("promote")["status"] == "OK");
    // Its failure was one of the old code.
    CHECK(process.inspect()["stable_unhealthy"] == "0");
    ores_vm_c_queue_free(queue);
}

// The larger version needs memory that a full tenant does not have, and so does going back from it.
void no_memory() {
    Process process("memory");
    process.open_many(4);
    Tenant& full = process.open_full("full");
    CHECK(process.stage(LARGER)["status"] == "OK");
    Fields got = process.change("traffic", "\t10000");
    CHECK(got["status"] == "OK" && got["on_candidate"] == "4" && got["members"] == "5" && process.on(LARGER) == 4);
    got = process.change("promote");
    CHECK(got["status"] == "BUSY" && got["reason"].find("1 tenant has not switched yet") == 0);
    CHECK(process.inspect()["stable_unhealthy"] == "1");
    CHECK(process.change("traffic", "\t0")["status"] == "OK" && process.change("abort")["status"] == "OK" && process.on(GOOD) == 5);

    CHECK(process.stage(LARGER)["status"] == "OK" && process.change("canary-start", "\t10000\t3,60000,0")["status"] == "OK");
    got = process.follow([&] { process.add_to_all(); });
    CHECK(got["canary"] == "rolled-back" && got["canary_failures"] == "1" && process.on(GOOD) == 5 && got["stable_unhealthy"] == "0");
    process.end(full);

    for (const char* const way : {"by-hand", "by-canary"}) {
        const bool canary = way[3] == 'c';
        CHECK(process.stage(LARGER)["status"] == "OK");
        if (canary) CHECK(process.change("canary-start", "\t10000\t1000000,60000,0")["status"] == "OK");
        else CHECK(process.change("traffic", "\t10000")["on_candidate"] == "4");
        Tenant& stuck = process.open_full(way);
        CHECK(process.on(LARGER) == 5);
        if (canary) {
            CHECK(process.change("canary-cancel")["status"] == "OK" && process.follow([] {})["canary"] == "rolled-back");
        } else {
            CHECK(process.change("traffic", "\t0")["on_candidate"] == "1" && process.change("abort")["status"] == "OK");
        }
        got = process.inspect();
        CHECK(got["candidate"] == "none" && got["stable_unhealthy"] == "1" && got["images"] == "1" && process.on(LARGER) == 1);
        CHECK(stuck.add());
        process.end(stuck);
        while (process.inspect()["images"] != "0") std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(process.inspect()["members"] == "4" && process.on(GOOD) == 4);
    }
}

// A version with one more kind of actor. A tenant cannot do without that kind while it has such an actor.
void an_added_actor() {
    Process process("added");
    process.open_many(5);
    Tenant& one = *process.tenants[2];
    std::int32_t status = -1;
    CHECK(!ores_vm_c_spawn(process.host, one.vm, KIND_MAIN + 1, &status));
    CHECK(process.stage(NEW_ACTOR)["status"] == "OK" && process.change("traffic", "\t10000")["on_candidate"] == "5");
    OresVmCActor* added = ores_vm_c_spawn(process.host, one.vm, KIND_MAIN + 1, &status);
    CHECK(added);
    // Back: all others go at once, and this one when the actor has ended.
    CHECK(process.change("traffic", "\t0")["on_candidate"] == "1" && process.change("abort")["status"] == "OK");
    Fields got = process.inspect();
    CHECK(got["candidate"] == "none" && got["stable_unhealthy"] == "1" && got["images"] == "1");
    CHECK(process.on(GOOD) == 4 && process.on(NEW_ACTOR) == 1);
    process.add_to_all();
    CHECK(ores_vm_c_stop_actor(process.host, added) == ORES_VM_C_OK);
    ores_vm_c_actor_free(added);
    while (process.inspect()["images"] != "0") std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(process.on(GOOD) == 5 && process.inspect()["stable_unhealthy"] == "0");

    // Promoted, and later a version without the kind.
    CHECK(process.stage(NEW_ACTOR)["status"] == "OK" && process.change("traffic", "\t10000")["on_candidate"] == "5");
    CHECK(process.change("promote")["status"] == "OK");
    added = ores_vm_c_spawn(process.host, one.vm, KIND_MAIN + 1, &status);
    CHECK(added && process.stage(BETTER)["status"] == "OK" && process.change("traffic", "\t10000")["on_candidate"] == "4");
    got = process.change("promote");
    CHECK(got["status"] == "BUSY" && got["reason"].find("an actor that the version does not have") != std::string::npos);
    CHECK(ores_vm_c_stop_actor(process.host, added) == ORES_VM_C_OK);
    ores_vm_c_actor_free(added);
    while (process.inspect()["on_candidate"] != "5") std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(process.change("promote")["status"] == "OK" && process.on(BETTER) == 5);
    process.add_to_all();
}

void canaries() {
    Process process("canary");
    process.open_many(40);
    CHECK(process.stage(FAILING)["status"] == "OK");
    CHECK(process.change("canary-start", "\t2000,10000\t30,60000,0")["status"] == "OK");
    CHECK(process.change("traffic", "\t0")["reason"] == "a canary runs");
    Fields ended = process.follow([&] { process.add_to_all(); });
    CHECK(ended["canary"] == "rolled-back" && ended["candidate"] == "none" && ended["stable"] == "host" && ended["canary_step"] == "1/2");
    CHECK(std::stoi(ended["canary_failures"]) >= 1 && process.on(GOOD) == 40);
    process.add_to_all();
    int hit = 0;
    for (const auto& tenant : process.tenants) hit += tenant->failed != 0;
    CHECK(hit > 0 && hit < 25); // the others never saw it
    CHECK(process.inspect()["images"] == "0");

    CHECK(process.stage(BETTER)["status"] == "OK");
    CHECK(process.change("canary-start", "\t1000,5000,10000\t30,60000,0")["status"] == "OK");
    int opened = 0;
    ended = process.follow([&] {
        process.add_to_all();
        if (++opened > 20) return;
        // Customers come and go meanwhile.
        process.open("new-" + std::to_string(opened));
        process.end(*process.tenants.front());
    });
    CHECK(ended["canary"] == "promoted" && ended["canary_failures"] == "0" && ended["canary_step"] == "3/3");
    CHECK(ended["stable"] == digest_of(libraries[BETTER - 1]) && process.on(BETTER) == 40);
    while (process.inspect()["members"] != "40") process.add_to_all();

    // One that waits after each step, and one that is stopped.
    CHECK(process.stage(LARGER)["status"] == "OK");
    CHECK(process.change("canary-start", "\t5000,10000\t30,60000,0,held")["status"] == "OK");
    CHECK(process.change("canary-continue")["reason"] == "this step has not passed yet");
    for (const char* step : {"1/2", "2/2"}) {
        for (Fields now; now["canary_waiting"] != "1" || now["canary_step"] != step; now = process.inspect()) process.add_to_all();
        CHECK(process.change("canary-continue")["status"] == "OK");
    }
    ended = process.follow([&] { process.add_to_all(); });
    CHECK(ended["canary"] == "promoted" && process.on(LARGER) == 40);
    CHECK(process.stage(GOOD)["status"] == "OK");
    CHECK(process.change("canary-start", "\t5000,10000\t30,60000,0")["status"] == "OK" && process.on(GOOD) > 0);
    CHECK(process.change("canary-cancel")["status"] == "OK");
    ended = process.follow([] {});
    CHECK(ended["canary"] == "rolled-back" && process.on(LARGER) == 40);
    // Nobody uses the version, so there is no evidence and it goes back.
    CHECK(process.stage(GOOD)["status"] == "OK");
    CHECK(process.change("canary-start", "\t10000\t30,300,0")["status"] == "OK");
    CHECK(process.follow([] {})["canary"] == "rolled-back");
}

// A thread is always in a poll that has nothing to do for a minute. The others do not wait for that.
void during_a_poll() {
    Process process("poll");
    process.patience_ms = 60000;
    (void)process.inspect(); // ends the poll before, or the next one
    (void)process.inspect();
    const auto begin = std::chrono::steady_clock::now();
    OresVmCGuest* guest = load(GOOD);
    char why[200];
    for (const char* name : {"a", "b", "c", "d", "e"}) CHECK(atto_vm_c_deploy_offer(process.deploy, name, guest, why, sizeof why) == ORES_VM_C_OK);
    ores_vm_c_guest_free(guest);
    (void)atto_vm_c_deploy_started(process.deploy);
    process.open_many(1);
    CHECK(std::chrono::steady_clock::now() - begin < std::chrono::seconds(20));
    process.patience_ms = 50;
    process.stop = true;
    (void)process.inspect();
}

void after_a_restart() {
    const std::string store = directory + "/store";
    const auto run = [&](const char* build, int version, const std::function<void(Process&)>& work) {
        Process process("again", GOOD, store.c_str(), build);
        CHECK(process.warning.empty());
        process.open_many(5);
        CHECK(process.on(version) == 5);
        work(process);
    };
    CHECK(mkdir(store.c_str(), 0700) == 0);
    run("one", GOOD, [&](Process& process) {
        CHECK(process.stage(BETTER)["status"] == "OK" && process.change("traffic", "\t10000")["status"] == "OK");
        CHECK(process.inspect()["after_restart"] == "host");
        CHECK(process.change("promote")["after_restart"] == digest_of(libraries[BETTER - 1]));
    });
    run("one", BETTER, [&](Process& process) {
        CHECK(process.inspect()["unconfirmed_starts"] == "1");
        CHECK(atto_vm_c_deploy_started(process.deploy) == ORES_VM_C_OK);
        CHECK(process.inspect().count("unconfirmed_starts") == 0);
        CHECK(process.stage(LARGER)["status"] == "OK" && process.change("traffic", "\t10000")["status"] == "OK"); // never promoted
    });
    for (int i = 0; i < 3; ++i) run("one", BETTER, [](Process&) {});
    run("one", GOOD, [](Process&) {}); // three starts that nobody called good
    run("two", GOOD, [](Process&) {}); // another build
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 7) return 2;
    libraries.assign(argv + 1, argv + 7);
    char name[] = "/tmp/atto-deploy-test-XXXXXX";
    CHECK(mkdtemp(name));
    directory = name;
    const std::pair<const char*, void (*)()> cases[] = {{"by_hand", by_hand}, {"refusals", refusals}, {"a_late_tenant", a_late_tenant},
                                                        {"no_memory", no_memory}, {"an_added_actor", an_added_actor}, {"canaries", canaries},
                                                        {"during_a_poll", during_a_poll}, {"after_a_restart", after_a_restart}};
    for (const auto& [title, work] : cases) {
        if (argc > 7 && std::strcmp(argv[7], title) != 0) continue;
        work();
        std::printf("%s OK\n", title);
        std::fflush(stdout);
    }
    CHECK(std::system(("rm -rf '" + directory + "'").c_str()) == 0);
    std::puts("TENANT_DEPLOY_PASS");
}
