// Real scheduler STOP -> retained DATA cleanup -> frame/ledger retirement.
#include "oreslang/runtime/ActorInvocationFrameBridge.hpp"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
using B=oreslang::runtime::ActorInvocationFrameBridge<2,4,64,128>;
using S=B::Status; using F=B::FrameStatus;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::abort(); } } while(0)
struct Fixture {
    OresNativeActorScheduler* scheduler=nullptr;
    OresNativeActorRef actor{};
    B* bridge=nullptr;
    B::Token turn{};
    B::FrameRef root{},inner{};
    B::Obligation pin{},cleanup{};
    OresNativeRetainedDataTicket retained{};
    std::atomic<int> entered{0},leave_data{0},fenced{0},settle{0},callbacks{0};
};
static void wait(std::atomic<int>& v) {
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(8);
    while(!v.load(std::memory_order_acquire)) {
        CHECK(std::chrono::steady_clock::now()<deadline);
        std::this_thread::yield();
    }
}
extern "C" void data(void* raw,std::size_t actor,std::uint64_t value) {
    auto& x=*static_cast<Fixture*>(raw);
    CHECK(actor==0&&value==17&&x.bridge->has_actor_lease());
    B::Selection sel{};
    CHECK(x.bridge->admit(B::Kind::Mail,x.turn)==S::Ok);
    CHECK(x.bridge->claim(sel)==S::Ok&&sel.token.sequence==x.turn.sequence);
    CHECK(x.bridge->push(x.turn,24,x.root).ok());
    CHECK(x.bridge->push(x.turn,16,x.inner).ok());
    std::uint8_t v=42;
    CHECK(x.bridge->write(x.turn,x.inner,0,&v,1).ok());
    CHECK(x.bridge->retain(x.turn,x.root,B::ObligationKind::Pin,x.pin).ok());
    CHECK(x.bridge->retain(x.turn,x.inner,B::ObligationKind::Cleanup,x.cleanup).ok());
    CHECK(x.bridge->prepare_await(x.turn)==S::Ok);
    CHECK(x.bridge->suspend(x.turn)==S::Ok);
    CHECK(ores_native_actor_scheduler_retain_current_data(x.scheduler,&x.retained));
    x.entered.store(1,std::memory_order_release);
    wait(x.leave_data);
}
extern "C" int cleanup(void* raw,std::size_t actor,OresNativeRetainedDataTicket ticket) {
    auto& x=*static_cast<Fixture*>(raw);
    CHECK(actor==0&&x.bridge->has_actor_lease());
    CHECK(ticket.execution_id==x.retained.execution_id&&ticket.slot_generation==x.retained.slot_generation);
    CHECK(x.callbacks.fetch_add(1)==0);
    CHECK(x.bridge->stop_and_request_cleanup()==S::Ok);
    B::Selection sel{};
    CHECK(x.bridge->claim(sel)==S::Ok&&sel.token.sequence==x.turn.sequence);
    CHECK(sel.dispatch==B::Ledger::Dispatch::CancelCleanup);
    CHECK(x.bridge->finish_after_guest_exit(x.turn,true)==S::Busy);
    B::Ledger::Snapshot ledger{};B::Frames::Snapshot frames{};
    CHECK(x.bridge->snapshot(ledger,frames));
    CHECK(ledger.live==1&&ledger.executing&&frames.live_frames==2&&frames.charged_bytes==40);
    std::uint8_t v=99;
    CHECK(x.bridge->read(x.turn,x.inner,0,&v,1).frame==F::NotRunning&&v==99);
    x.fenced.store(1,std::memory_order_release);
    wait(x.settle);
    CHECK(x.bridge->release(x.turn,x.pin).ok());
    CHECK(x.bridge->finish_after_guest_exit(x.turn,true)==S::Busy);
    CHECK(x.bridge->snapshot(ledger,frames)&&ledger.live==1&&frames.charged_bytes==40);
    CHECK(x.bridge->release(x.turn,x.cleanup).ok());
    CHECK(x.bridge->release(x.turn,x.cleanup).frame==F::Stale);
    CHECK(x.bridge->finish_after_guest_exit(x.turn,true)==S::Ok);
    CHECK(x.bridge->snapshot(ledger,frames)&&ledger.live==0&&frames.live_frames==0&&frames.charged_bytes==0);
    return 1;
}
int main() {
    for(unsigned i=0;i<32;++i) {
        Fixture x;
        x.scheduler=ores_native_actor_scheduler_open(1,2,1,data,&x);
        CHECK(x.scheduler&&ores_native_actor_scheduler_configure_retained_cleanup(x.scheduler,cleanup));
        x.actor=ores_native_actor_scheduler_spawn(x.scheduler,0);
        CHECK(x.actor.scheduler_domain);
        B bridge(x.scheduler,x.actor,1234);x.bridge=&bridge;
        CHECK(ores_native_actor_scheduler_send(x.scheduler,x.actor,17));
        wait(x.entered);
        CHECK(ores_native_actor_scheduler_stop_sealed(x.scheduler,x.actor));
        CHECK(!ores_native_actor_scheduler_poll_done(x.scheduler,x.actor));
        x.leave_data.store(1,std::memory_order_release);
        wait(x.fenced);
        CHECK(!ores_native_actor_scheduler_poll_done(x.scheduler,x.actor));
        CHECK(ores_native_actor_scheduler_retained_data_count(x.scheduler,x.actor)==1);
        CHECK(x.bridge->release(x.turn,x.pin).admission==S::Unauthorized);
        CHECK(!ores_native_actor_scheduler_abandon_retained_data(x.scheduler,x.retained));
        x.settle.store(1,std::memory_order_release);
        CHECK(ores_native_actor_scheduler_wait_done(x.scheduler,x.actor));
        CHECK(x.callbacks.load()==1);
        CHECK(!ores_native_actor_scheduler_retained_cleanup_failed(x.scheduler,x.actor));
        OresNativeActorTerminalState terminal{};
        CHECK(ores_native_actor_scheduler_terminal_state(x.scheduler,x.actor,&terminal));
        CHECK(terminal.kind==ORES_NATIVE_TERMINATION_STOPPED&&terminal.abandoned_user_messages==1);
        CHECK(ores_native_actor_scheduler_drain(x.scheduler));
        ores_native_actor_scheduler_retire(x.scheduler);
        CHECK(ores_native_actor_scheduler_try_destroy(x.scheduler));
    }
    std::puts("INVOCATION_STOP_OBLIGATIONS_PASS cases=32");
}
