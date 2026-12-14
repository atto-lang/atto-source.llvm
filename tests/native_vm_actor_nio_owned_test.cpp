#include "oreslang/runtime/NativeOresVMActorNio.hpp"
#include "oreslang/runtime/NativeOresVMNio.h"

#if defined(NDEBUG)
#undef NDEBUG
#endif
#include <atomic>
#include <algorithm>
#include <mutex>
#include <set>
#include <vector>
#include <sys/socket.h>
#include <netinet/in.h>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <fcntl.h>
#include <sys/epoll.h>
#include <unistd.h>

using namespace oreslang::runtime;
extern "C" void no_guest(void*, size_t, uint64_t) { std::abort(); }

static OresNativeVMConfig configuration() {
    OresNativeVMConfig cfg{};
    for (int i = 0; i < ORES_NATIVE_VM_DOMAIN_COUNT; ++i) {
        cfg.domains[i].actor_slots = 2;
        cfg.domains[i].mailbox_capacity = 4;
        cfg.domains[i].carrier_workers = 1;
        cfg.domains[i].on_message = &no_guest;
    }
    return cfg;
}
static OresNativeNioWatch watch(OresNativeVM* vm,
                                NativeTransportCallbackGate& gate, int fd) {
    for (int n = 0; n < 3000; ++n) {
        OresNativeNioWatch result{};
        if (vm_nio_actor_try_watch(vm, gate, fd, EPOLLIN, &result)) {
            assert(result.ticket);
            return result;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(false && "timed out registering owned VM NIO watch");
    return {};
}
static ActorNioCompletion pop(OresNativeVM* vm) {
    for (int n = 0; n < 3000; ++n) {
        ActorNioCompletion result{};
        if (vm_nio_actor_try_pop(vm, &result)) {
            assert(result.lease_id != 0);
            return result;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(false && "timed out consuming owned VM NIO completion");
    return {};
}
static bool cancel(OresNativeVM* vm, OresNativeNioWatch watch_value) {
    for (int n = 0; n < 3000; ++n) {
        if (vm_nio_actor_try_cancel(vm, watch_value)) return true;
        std::this_thread::yield();
    }
    return false;
}


// Host-only: occupy every SHARED carrier; actual NIO and a separate MAIN
// domain continue. Same-domain actor CONTROL must remain single-flight.
struct MixedProgress {
    std::atomic<unsigned> entered{0}, exited{0}, supervisor{0}, local_control{0};
    std::atomic<uint64_t> work{0};
    std::atomic<bool> release{false};
    std::mutex mutex;
    std::set<std::thread::id> carriers;
};
static void mixed_cpu(void* opaque, size_t, uint64_t value) {
    auto& m = *static_cast<MixedProgress*>(opaque);
    assert(value == 1);
    {
        std::lock_guard<std::mutex> lock(m.mutex);
        m.carriers.insert(std::this_thread::get_id());
    }
    m.entered.fetch_add(1, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!m.release.load(std::memory_order_acquire)) {
        assert(std::chrono::steady_clock::now() < deadline);
        m.work.fetch_add(1, std::memory_order_relaxed);
    }
    m.exited.fetch_add(1, std::memory_order_release);
}
static void mixed_supervisor(void* opaque, size_t, uint64_t value) {
    auto& m = *static_cast<MixedProgress*>(opaque);
    assert(value == 2);
    m.supervisor.fetch_add(1, std::memory_order_release);
}
static void mixed_local_control(void* opaque, size_t, uint64_t value) {
    auto& m = *static_cast<MixedProgress*>(opaque);
    assert(value == 3);
    assert(m.release.load(std::memory_order_acquire));
    m.local_control.fetch_add(1, std::memory_order_release);
}
static void await_count(std::atomic<unsigned>& count, unsigned expected) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (count.load(std::memory_order_acquire) < expected) {
        assert(std::chrono::steady_clock::now() < deadline);
        std::this_thread::yield();
    }
    assert(count.load(std::memory_order_acquire) == expected);
}
static void mixed_progress(unsigned n) {
    MixedProgress m;
    auto cfg = configuration();
    auto& shared = cfg.domains[ORES_NATIVE_VM_SHARED];
    shared.actor_slots = n;
    shared.carrier_workers = n;
    shared.on_message = mixed_cpu;
    shared.on_control = mixed_local_control;
    shared.context = &m;
    auto& main = cfg.domains[ORES_NATIVE_VM_MAIN];
    main.on_control = mixed_supervisor;
    main.context = &m;
    auto* vm = ores_native_vm_open(&cfg);
    assert(vm);
    assert(ores_native_vm_start_main_control_loop(vm));
    assert(ores_native_vm_enable_nio(vm, 1, 0, 1));
    auto sup = ores_native_vm_spawn(vm, ORES_NATIVE_VM_MAIN, 0);
    assert(sup.scheduler_domain);
    std::vector<OresNativeActorRef> actors;
    for (unsigned i=0;i<n;++i) {
        auto a=ores_native_vm_spawn(vm, ORES_NATIVE_VM_SHARED, i);
        assert(a.scheduler_domain);
        actors.push_back(a);
    }
    for (auto a:actors)
        assert(ores_native_vm_try_send(vm, ORES_NATIVE_VM_SHARED, a, 1)==ORES_NATIVE_SEND_ACCEPTED);
    await_count(m.entered,n);
    {
        std::lock_guard<std::mutex> lock(m.mutex);
        assert(m.carriers.size()==n);
    }
    assert(ores_native_vm_started_carriers(vm, ORES_NATIVE_VM_SHARED)==n);
    const int listener=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);
    assert(listener>=0);
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    assert(::bind(listener,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))==0);
    assert(::listen(listener,1)==0);
    socklen_t length=sizeof(addr);
    assert(::getsockname(listener,reinterpret_cast<sockaddr*>(&addr),&length)==0);
    const int writer=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);
    assert(writer>=0);
    assert(::connect(writer,reinterpret_cast<sockaddr*>(&addr),length)==0);
    const int reader=::accept4(listener,nullptr,nullptr,SOCK_NONBLOCK|SOCK_CLOEXEC);
    assert(reader>=0);
    NativeTransportCallbackGate gate(17,19,23,29);
    assert(ores_native_vm_publish_control(vm, ORES_NATIVE_VM_SHARED, actors[0],3));
    const auto prior=m.work.load(std::memory_order_relaxed);
    uint64_t max_ns=0;
    for(unsigned i=0;i<32;++i) {
        const auto start=std::chrono::steady_clock::now();
        const auto w=watch(vm,gate,reader);
        const unsigned char byte=static_cast<unsigned char>(i);
        assert(::write(writer,&byte,1)==1);
        auto completed=pop(vm);
        assert(completed.event.outcome==ORES_NATIVE_NIO_READY);
        assert(completed.event.watch.ticket==w.ticket);
        unsigned char got=255;
        assert(::read(reader,&got,1)==1&&got==byte);
        assert(vm_nio_actor_acknowledge(vm,completed));
        assert(ores_native_vm_publish_control(vm,ORES_NATIVE_VM_MAIN,sup,2));
        await_count(m.supervisor,i+1);
        const auto elapsed=std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now()-start).count();
        max_ns=std::max(max_ns,static_cast<uint64_t>(elapsed));
        assert(m.exited.load(std::memory_order_acquire)==0);
        assert(m.local_control.load(std::memory_order_acquire)==0);
    }
    assert(m.work.load(std::memory_order_relaxed)>prior);
    gate.stop_admission();
    assert(gate.try_drain());
    const auto wakes=ores_native_vm_control_wakes_dispatched(vm);
    assert(ores_native_vm_control_notify(vm,ORES_NATIVE_VM_SHARED));
    const auto wake_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while(ores_native_vm_control_wakes_dispatched(vm)==wakes) {
        assert(std::chrono::steady_clock::now()<wake_deadline);
        std::this_thread::yield();
    }
    assert(m.exited.load(std::memory_order_acquire)==0);
    m.release.store(true,std::memory_order_release);
    await_count(m.exited,n);
    await_count(m.local_control,1);
    for(auto a:actors) {
        assert(ores_native_vm_stop(vm,ORES_NATIVE_VM_SHARED,a));
        assert(ores_native_vm_wait_done(vm,ORES_NATIVE_VM_SHARED,a));
    }
    assert(ores_native_vm_stop(vm,ORES_NATIVE_VM_MAIN,sup));
    assert(ores_native_vm_wait_done(vm,ORES_NATIVE_VM_MAIN,sup));
    assert(vm_nio_actor_stop(vm));
    ::close(reader); ::close(writer); ::close(listener);
    assert(ores_native_vm_close(vm));
    std::printf("NATIVE_MIXED_PROGRESS_PASS carriers=%u tcp=32 control=32 same_domain_deferred=1 max_ns=%llu\n",
        n, static_cast<unsigned long long>(max_ns));
}

int main() {
    for(unsigned n:{1u,2u,4u}) mixed_progress(n);
    auto cfg = configuration();
    auto* vm = ores_native_vm_open(&cfg);
    assert(vm != nullptr);
    assert(ores_native_vm_enable_nio(vm, 1, 0, 1));
    NativeTransportCallbackGate gate(17, 19, 23, 29);
    int p[2]{-1, -1};
    assert(::pipe2(p, O_NONBLOCK | O_CLOEXEC) == 0);
    const auto w = watch(vm, gate, p[0]);
    // The irreversible actor-owned mode prevents a legacy C consumer
    // from silently consuming a record without its callback permit.
    OresNativeNioCompletion raw{};
    assert(!ores_native_vm_nio_try_pop(vm, &raw));
    assert(!ores_native_vm_nio_try_cancel(vm, w));
    assert(::write(p[1], "x", 1) == 1);
    auto completed = pop(vm);
    assert(completed.event.outcome == ORES_NATIVE_NIO_READY);
    assert(completed.event.watch.ticket == w.ticket);
    assert(completed.owner.slab == gate.binding().slab);
    gate.stop_admission();
    assert(!gate.try_drain());
    assert(!vm_nio_actor_try_watch(vm, gate, p[0], EPOLLIN, &raw.watch));
    auto forged = completed;
    ++forged.owner.slab;
    assert(!vm_nio_actor_acknowledge(vm, forged));
    forged = completed;
    ++forged.lease_id;
    assert(!vm_nio_actor_acknowledge(vm, forged));
    forged = completed;
    forged.event.fd = -1;
    assert(!vm_nio_actor_acknowledge(vm, forged));
    forged = completed;
    forged.event.events ^= EPOLLOUT;
    assert(!vm_nio_actor_acknowledge(vm, forged));
    forged = completed;
    forged.event.outcome = ORES_NATIVE_NIO_STOPPED;
    assert(!vm_nio_actor_acknowledge(vm, forged));

    // The reactor has already popped this readiness and may accept another
    // watch of its FD. But the actor-owned ledger must retain exclusive FD
    // ownership until physical callback acknowledgment.
    NativeTransportCallbackGate overlap_gate(17, 19, 99, 119);
    OresNativeNioWatch overlap{};
    assert(!vm_nio_actor_try_watch(vm, overlap_gate, p[0], EPOLLIN, &overlap));
    assert(!gate.try_drain());

    // The downstream carrier owns the completion until its last actor
    // memory access. Releasing the receipt early is not sufficient.
    std::atomic<bool> entered{false};
    std::atomic<bool> finish{false};
    std::thread consumer([&] {
        entered.store(true, std::memory_order_release);
        while (!finish.load(std::memory_order_acquire))
            std::this_thread::yield();
        assert(vm_nio_actor_acknowledge(vm, completed));
    });
    while (!entered.load(std::memory_order_acquire))
        std::this_thread::yield();
    assert(!gate.try_drain());
    finish.store(true, std::memory_order_release);
    consumer.join();
    assert(!vm_nio_actor_acknowledge(vm, completed)); // double completion
    assert(gate.try_drain());
    // The same FD may be rearmed only AFTER the previous owner has actually
    // acknowledged its completion. The readiness byte remains unread.
    const auto rearmed = watch(vm, overlap_gate, p[0]);
    assert(rearmed.ticket != w.ticket);
    auto renewed = pop(vm);
    assert(renewed.event.watch.ticket == rearmed.ticket);
    assert(renewed.event.outcome == ORES_NATIVE_NIO_READY);
    overlap_gate.stop_admission();
    assert(!overlap_gate.try_drain());
    assert(vm_nio_actor_acknowledge(vm, renewed));
    assert(overlap_gate.try_drain());
    ::close(p[0]); ::close(p[1]);

    // Cancelled terminal work must also be acknowledged; the old C API
    // remains unable to consume these actor-owned completions.
    NativeTransportCallbackGate cancel_gate(17, 19, 24, 30);
    int c[2]{-1, -1};
    assert(::pipe2(c, O_NONBLOCK | O_CLOEXEC) == 0);
    const auto cancelled_watch = watch(vm, cancel_gate, c[0]);
    assert(cancel(vm, cancelled_watch));
    assert(!vm_nio_actor_try_cancel(vm, cancelled_watch));
    auto cancelled = pop(vm);
    assert(cancelled.event.outcome == ORES_NATIVE_NIO_CANCELLED);
    cancel_gate.stop_admission();
    assert(!cancel_gate.try_drain());
    assert(vm_nio_actor_acknowledge(vm, cancelled));
    assert(cancel_gate.try_drain());
    ::close(c[0]); ::close(c[1]);

    // VM-backed native NIO stop is host-only and joins the reactor. The
    // STOPPED terminal envelope still holds a callback permit until ack.
    NativeTransportCallbackGate stop_gate(17, 19, 25, 31);
    int s[2]{-1, -1};
    assert(::pipe2(s, O_NONBLOCK | O_CLOEXEC) == 0);
    const auto stopped_watch = watch(vm, stop_gate, s[0]);
    stop_gate.stop_admission();
    assert(vm_nio_actor_stop(vm));
    assert(!stop_gate.try_drain());
    auto stopped = pop(vm);
    assert(stopped.event.watch.ticket == stopped_watch.ticket);
    assert(stopped.event.outcome == ORES_NATIVE_NIO_STOPPED);
    assert(vm_nio_actor_acknowledge(vm, stopped));
    assert(stop_gate.try_drain());
    ::close(s[0]); ::close(s[1]);

    assert(ores_native_vm_close(vm));

    // A backend that selected the legacy C mode must never switch to
    // owned completion consumption, including when its queue is empty.
    auto* legacy = ores_native_nio_open(1, 0, 1);
    assert(legacy);
    assert(!ores_native_nio_try_pop(legacy, &raw)); // selects C mode
    NativeTransportCallbackGate foreign(17, 19, 26, 32);
    OresNativeNioWatch blocked{};
    assert(!nio_actor_try_watch(legacy, foreign, -1, EPOLLIN, &blocked));
    foreign.stop_admission();
    assert(foreign.try_drain());
    ores_native_nio_close(legacy);
    std::puts("NATIVE_VM_ACTOR_NIO_OWNED_OK");
}
