#include "../runtime/theatre_dispatch.hpp"
#include <cassert>
#include <atomic>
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
static std::atomic<bool> hold_handler{false};
static int notify_fd = -1, resume_fd = -1;

#ifdef ATTO_CAPTURE_RECEIPT
// Observe the real ticket without exposing the private physical actor ref.
static int32_t captured_ref;
static uint64_t captured_ticket;
static atto_host_receipt_route_v1 captured_route;
extern "C" int32_t __real_atto_host_actor_send_ticket(
    int32_t, int64_t, const atto_host_receipt_route_v1 *, uint64_t *);
extern "C" int32_t __wrap_atto_host_actor_send_ticket(
    int32_t ref, int64_t value, const atto_host_receipt_route_v1 *route, uint64_t *ticket) {
    const int result = __real_atto_host_actor_send_ticket(ref,value,route,ticket);
    if (!result) {
        captured_ref = ref;
        captured_ticket = *ticket;
        captured_route = *route;
    }
    return result;
}
static void check_pin(bool live) {
    atto_host_ticket_state_v1 state{};
    assert(captured_ticket != 0);
    int rc = atto_host_actor_ticket_snapshot(captured_ref,captured_ticket,&captured_route,&state);
    assert(rc == (live ? 0 : -1));
    if (live) assert(state != ATTO_TICKET_PROCESSED);
}
#else
static void check_pin(bool) {}
#endif

[[noreturn]] static void crash() {
    kill(getpid(), SIGKILL);
    _exit(99);
}
extern "C" void atto_actor_init(int32_t type) { assert(type == 3 || type == 4); }
extern "C" void atto_actor_receive(int32_t type, int64_t value, int64_t) {
    assert(type == 3);
    while (hold_handler.load()) std::this_thread::sleep_for(1ms);
    if (value == 4101 && notify_fd >= 0) {
        char signal = 0;
        assert(write(notify_fd, "!", 1) == 1);
        assert(read(resume_fd, &signal, 1) == 1 && signal == '!');
    }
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

static void late(const char *path) {
    // Fork before opening the database or starting native runtime threads.
    int started[2], transferred[2];
    assert(pipe(started) == 0 && pipe(transferred) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(started[1]);
        close(transferred[0]);
        char signal = 0;
        assert(read(started[0], &signal, 1) == 1 && signal == '!');
        Inbox successor(path,7,5);
        successor.takeover(7);
        for (I actor : {400,500}) assert(successor.inspect(actor)->phase == "uncertain");
        assert(write(transferred[1], "!", 1) == 1);
        _exit(0);
    }
    close(started[0]);
    close(transferred[1]);
    notify_fd = started[1];
    resume_fd = transferred[0];
    Inbox old(path,7,5);
    old.takeover(6);
    old.register_actor(400,3);
    old.register_actor(500,3);
    old.admit(old.bind("time.expired",400),4000,4001);
    old.admit(old.bind("owner.expired",500),4100,4101);

    Dispatch slow(old,400);
    hold_handler = true;
    rejects([&]{ slow.one(5ms); }, "worker timeout");
    check_pin(true);
    assert(!slow.reap());
    rejects([&]{ slow.one(5ms); }, "prior handler still running");
    hold_handler = false;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!slow.reap()) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
    check_pin(false);
    assert(slow.reap() && old.inspect(400)->phase == "started");

    Dispatch moving(old,500);
    rejects([&]{ moving.one(10s); }, "stale controller");
    check_pin(false);
    assert(moving.reap());
    int status;
    assert(waitpid(pid,&status,0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(notify_fd);
    close(resume_fd);
    atto_actor_finish();
    assert(seen == std::vector<I>({4001,4101}));

    Inbox verifier(path,7,5);
    verifier.takeover(8);
    for (I actor : {400,500}) {
        auto h = verifier.inspect(actor).value();
        assert(h.phase == "uncertain");
        rejects([&]{ verifier.start(actor); }, "blocked by unsettled head");
        // The test has independently observed both actual handler effects.
        verifier.reconcile(actor,h,true);
        assert(!verifier.inspect(actor));
    }
    std::cout << "PASS timeout pin, physical retirement, concurrent epoch loss and reconciliation\n";
}

static void turns(const char *path) {
    using Decision = Inbox::Decision;
    auto die = [&](bool after) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            Inbox a(path,7,5);
            a.takeover(after ? 10 : 9);
            if (!after) {
                a.register_actor(600,3,0);
                a.register_actor(700,3,0);
                a.bind("turn.output",700);
                a.admit(a.bind("turn.input",600),3001,42);
            }
            assert(a.checkpoint(600) == 0 && a.inspect(600)->value == 42);
            auto b = a.resolve("turn.output");
            if (after) {
                auto stale = b;
                ++stale.revision;
                rejects([&] {
                    a.atomic_turn(600,[&](I,I) {
                        return Decision{99,{{b,99},{stale,100}}};
                    });
                }, "stale binding");
                assert(!a.relay_one(700) && a.checkpoint(600) == 0 && a.inspect(600));
            }
            assert(a.atomic_turn(600,[&](I state,I value) {
                if (!after) crash();
                return Decision{state+value,{{b,1},{b,2}}};
            }));
            crash();
        }
        int status = 0;
        assert(waitpid(child,&status,0) == child && WIFSIGNALED(status)
               && WTERMSIG(status) == SIGKILL);
    };
    die(false);
    die(true);
    Inbox a(path,7,5);
    a.takeover(11);
    rejects([&]{ a.start(700); }, "transactional handler required");
    assert(a.checkpoint(600) == 42 && !a.inspect(600));
    auto b = a.resolve("turn.output");
    for (int i=0; i<128; ++i) a.admit(b,5000+i,0);
    a.transfer_address(b,600);
    rejects([&]{ a.relay_one(700); }, "mailbox full");
    assert(!a.relay_one(700,false) && a.pending_for(700));
    auto add = [](I s,I v) { return Decision{s+v,{}}; };
    for (int i=0; i<128; ++i) assert(a.atomic_turn(700,add));
    assert(a.relay_one(700) && a.relay_one(700) && !a.relay_one(700));
    assert(!a.inspect(600) && a.inspect(700)->value == 1);
    assert(a.atomic_turn(700,add) && a.inspect(700)->value == 2);
    Inbox successor(path,7,5);
    rejects([&]{
        a.atomic_turn(700,[&](I s,I v) {
            successor.takeover(12);
            return add(s,v);
        });
    }, "stale controller");
    assert(successor.checkpoint(700) == 1 && successor.atomic_turn(700,add));
    assert(successor.checkpoint(700) == 3 && !successor.inspect(700));
    successor.admit(successor.resolve("turn.input"),6001,4);
    auto step = pump_turns(successor,[&](I id,I state,I value) {
        assert(id == 600);
        return add(state,value);
    });
    assert(step.processed == 1 && successor.checkpoint(600) == 46);
    std::cout << "PASS atomic turns, rollback, crash, transfer, backpressure and stale owner\n";
}

int main(int argc, char **argv) {
    assert(argc == 3);
    std::string mode = argv[1];
    const char *path = argv[2];
    if (mode == "turns") { turns(path); return 0; }
    if (mode == "late") { late(path); return 0; }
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
