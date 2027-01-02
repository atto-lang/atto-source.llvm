#include "../runtime/theatre_dispatch.hpp"
#include <cassert>
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#include <iostream>
#include <mutex>

using namespace atto::theatre;
using namespace std::chrono_literals;
extern "C" void atto_actor_finish();
static std::mutex mu;
static std::vector<I> seen;
static bool interrupt_handler;
[[noreturn]] static void crash() {
    kill(getpid(), SIGKILL);
    _exit(99);
}
extern "C" void atto_actor_init(int32_t type) { assert(type == 3 || type == 4); }
extern "C" void atto_actor_receive(int32_t type, int64_t value, int64_t) {
    assert(type == 3);
    if (interrupt_handler) { assert(value == -41); crash(); }
    std::lock_guard<std::mutex> guard(mu);
    seen.push_back(value);
}
template<class F> static void rejects(F f, const char *reason) {
    try { f(); } catch (const std::runtime_error &e) {
        if (std::string(e.what()) == reason) return;
        throw;
    }
    throw std::logic_error("expected refusal");
}

static void seed(const char *path) {
    Inbox a(path,7,5,true);
    a.takeover(0);
    a.register_actor(100,3);
    a.register_actor(200,3);
    a.register_actor(300,4);
    auto primary = a.bind("pay.primary",100);
    auto alias = a.bind("pay.secondary",100);
    auto removed = a.bind("pay.old",100);
    a.unbind(removed);
    rejects([&]{ a.transfer_address(primary,300); }, "incompatible protocol");
    I seq = a.admit(primary,1,-41);
    auto moved = a.transfer_address(primary,200);
    assert(a.admit(primary,1,-41) == seq);
    rejects([&]{ a.admit(primary,2,88); }, "stale binding");
    for (I i = 2; i <= 128; ++i) a.admit(alias,i,i);
    rejects([&]{ a.admit(alias,129,129); }, "mailbox full");
    a.admit(moved,200,900);
    crash(); // no destructor, checkpoint or graceful shutdown
}

static void rollback(const char *path) {
    Store db(path,false);
    db.transaction([&]() -> int {
        db.sql("DELETE FROM theatre_name");
        db.sql("DELETE FROM theatre_mail");
        crash();
    });
}

static void interrupt(const char *path) {
    Inbox b(path,7,5);
    b.takeover(1);
    assert(b.addresses(100).size() == 1 && b.addresses(100).at(0).name == "pay.secondary");
    assert(b.resolve("pay.primary").actor == 200);
    assert(b.resolve("pay.secondary").actor == 100);
    rejects([&]{ b.resolve("pay.old"); }, "unknown address");
    interrupt_handler = true;
    Dispatch first(b,100);
    first.one(5s);
    std::abort();
}

static void recover(const char *path) {
    rejects([&]{ Inbox wrong(path,8,5); }, "wrong database scope");
    Inbox c(path,7,5), old(path,7,5);
    old.takeover(2);
    auto h = old.inspect(100).value();
    assert(h.id == 1 && h.phase == "uncertain" && h.value == -41);
    rejects([&]{ old.start(100); }, "blocked by unsettled head");
    Recovery replacement(c,3);
    auto step = replacement.pump(5s);
    assert(step.processed == 1 && step.blocked == std::vector<I>{100});
    rejects([&]{ old.takeover(3); }, "lost takeover");
    rejects([&]{ old.reconcile(100,h,true); }, "stale controller");
    auto alias = c.resolve("pay.secondary");
    Binding forged = alias;
    forged.ns++;
    rejects([&]{ c.admit(forged,2,2); }, "wrong binding scope");
    rejects([&]{ c.admit(alias,2,99); }, "message ID conflict");
    rejects([&]{ c.admit(alias,129,129); }, "mailbox full");
    c.reconcile(100,h,false); // test handler died before producing any effect
    rejects([&]{ c.reconcile(100,h,false); }, "stale delivery");
    for (int i=0; i<128; ++i) assert(replacement.pump(5s).processed == 1);
    assert(!replacement.pump(5s).processed);
    c.admit(alias,2,2);
    assert(!replacement.pump(5s).processed);
    c.admit(alias,129,129);
    (void)c.start(100);
    atto_actor_finish();
    assert(seen.size() == 129 && seen[1] == -41 && seen[0] == 900);
    for (I i=2; i<=128; ++i) assert(seen[i] == i);
}

static void verify(const char *path) {
    Inbox d(path,7,5);
    d.takeover(4);
    assert(!d.inspect(200));
    auto h = d.inspect(100).value();
    assert(h.id == 129 && h.phase == "uncertain");
    // Simulate independent proof of completion. Never retry this item.
    d.reconcile(100,h,true);
    assert(!d.inspect(100));
    auto b = d.resolve("pay.primary");
    auto back = d.transfer_address(b,100);
    auto again = d.transfer_address(back,200);
    assert(again.revision != b.revision);
    rejects([&]{ d.unbind(b); }, "stale binding");
    assert(d.admit(b,200,900) > 0 && !d.inspect(200));
}

static void race(const char *path) {
    // Independent connections compete for the same observed epoch.
    pid_t workers[2];
    for (auto &pid : workers) {
        pid = fork();
        assert(pid >= 0);
        if (!pid) {
            Inbox candidate(path,7,5);
            try {
                candidate.takeover(5);
                _exit(0);
            } catch (const std::runtime_error &e) {
                if (std::string(e.what()) == "lost takeover") _exit(1);
                throw;
            }
        }
    }
    int winners = 0;
    for (auto pid : workers) {
        int status = 0;
        assert(waitpid(pid,&status,0) == pid && WIFEXITED(status));
        assert(WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 1);
        if (!WEXITSTATUS(status)) ++winners;
    }
    assert(winners == 1);
    Inbox observer(path,7,5);
    assert(observer.observed_epoch() == 6);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    std::string mode = argv[1];
    const char *path = argv[2];
    if (mode == "recover") { recover(path); return 0; }
    if (mode == "verify") { verify(path); race(path); return 0; }
    assert(mode == "seed" || mode == "rollback" || mode == "interrupt");
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        if (mode == "seed") seed(path);
        else if (mode == "rollback") rollback(path);
        else interrupt(path);
        _exit(98);
    }
    int status = 0;
    assert(waitpid(child,&status,0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    std::cout << "SIGKILL confirmed at " << mode << '\n';
}
