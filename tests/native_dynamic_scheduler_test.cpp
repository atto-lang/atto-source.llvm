// Native scheduler integration: channel producer only posts an advisory wake.
// The authenticated actor WAKE turn owns selection and all guest-visible work.
#include "oreslang/runtime/NativeDynamicSelectPark.hpp"
#include "oreslang/runtime/NativeDynamicI64ReadPlan.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <semaphore>

using namespace std::chrono_literals;
using Plan = oreslang::runtime::NativeDynamicI64ReadPlan<1,2,3,2>;

static void check(bool ok, int line) noexcept {
    if (!ok) { std::fprintf(stderr, "scheduler select check failed at %d\n",line); std::abort(); }
}
#define CHECK(x) check((x),__LINE__)

struct Probe {
    OresNativeActorScheduler* scheduler{};
    OresNativeActorRef actor{};
    Plan plan;
    Plan::Handle wait;
    std::shared_ptr<Plan::Channel> channel=std::make_shared<Plan::Channel>();
    std::binary_semaphore armed{0}, done{0};
    std::uint64_t turns=0;

    void park() {
        CHECK(oreslang::runtime::park_dynamic_select(
            *wait,scheduler,actor,1,turns+1,1,plan.version()));
    }
    static void no_timers(void* ctx,std::size_t,std::uint64_t) {
        auto& p=*static_cast<Probe*>(ctx);
        p.plan.put_after(2,60000);
        p.wait=p.plan.select_live();
        CHECK(!oreslang::runtime::park_dynamic_select(
            *p.wait,p.scheduler,p.actor,1,1,1,p.plan.version()));
        CHECK(p.wait->pending() && !ores_native_actor_scheduler_outstanding_wake_loans(p.scheduler,p.actor));
        p.plan.remove(2);
        p.plan.put(1,p.channel);
        p.park();
        CHECK(!p.wait->pump()); // early owner scan still settles the transferred loan
        CHECK(p.wait->cancel());
    }
    static void cancelled(void* ctx,std::size_t,OresNativeWakeTicket ticket,OresNativeWakeOutcome outcome) {
        auto& p=*static_cast<Probe*>(ctx);
        CHECK(outcome==ORES_NATIVE_WAKE_READY);
        CHECK(ores_native_actor_scheduler_is_current_ready_wake(p.scheduler,ticket));
        CHECK(!p.wait->pending() && !p.wait->result() && !p.channel->pending_readers());
        p.done.release();
    }
    static void data(void* ctx,std::size_t slot,std::uint64_t payload) {
        auto& p=*static_cast<Probe*>(ctx);
        CHECK(slot==0 && payload==1 && ores_native_actor_scheduler_is_current_actor(p.scheduler,p.actor));
        p.plan.put(1,p.channel);
        p.plan.put_after(2,60000);
        p.wait=p.plan.select_live();
        CHECK(!oreslang::runtime::park_dynamic_select(
            *p.wait,p.scheduler,p.actor,1,0,1,p.plan.version()));
        CHECK(!ores_native_actor_scheduler_outstanding_wake_loans(p.scheduler,p.actor));
        p.park();
        p.armed.release();
    }
    static void wake(void* ctx,std::size_t slot,OresNativeWakeTicket ticket,OresNativeWakeOutcome outcome) {
        auto& p=*static_cast<Probe*>(ctx);
        CHECK(slot==0 && outcome==ORES_NATIVE_WAKE_READY);
        CHECK(ores_native_actor_scheduler_is_current_ready_wake(p.scheduler,ticket));
        CHECK(ticket.continuation_generation==++p.turns && ticket.descriptor_generation==p.plan.version());
        CHECK(p.wait->pump());
        auto result=p.wait->result().value();
        CHECK(!p.channel->pending_readers());
        if (p.turns==1) {
            CHECK(result.key==1 && result.read.value==42 && !result.timeout);
            CHECK(ores_native_actor_scheduler_timers_fired(p.scheduler)==0);
            p.plan.put_after(2,20);
            p.wait=p.plan.select_live();
            if (p.wait->pending()) { p.park(); return; }
            // An arbitrarily delayed carrier may find the deadline already due.
            CHECK(p.wait->result().value().timeout);
        } else {
            CHECK(p.turns==2 && result.key==2 && result.timeout);
        }
        p.done.release();
    }
};

static void rejected_timer() {
    Probe p;
    p.scheduler=ores_native_actor_scheduler_open_with_wakes(1,2,1,Probe::no_timers,nullptr,nullptr,Probe::cancelled,&p);
    CHECK(p.scheduler);
    p.actor=ores_native_actor_scheduler_spawn(p.scheduler,0);
    CHECK(p.actor.generation && ores_native_actor_scheduler_send(p.scheduler,p.actor,1));
    CHECK(p.done.try_acquire_for(10s));
    CHECK(ores_native_actor_scheduler_drain(p.scheduler));
    CHECK(ores_native_actor_scheduler_wakes_completed(p.scheduler)==1);
    CHECK(!ores_native_actor_scheduler_outstanding_wake_loans(p.scheduler,p.actor));
    ores_native_actor_scheduler_retire(p.scheduler);
    CHECK(ores_native_actor_scheduler_drain(p.scheduler));
    CHECK(ores_native_actor_scheduler_try_destroy(p.scheduler));
}

int main() {
    rejected_timer();
    Probe p;
    p.scheduler=ores_native_actor_scheduler_open_with_wakes(1,2,1,Probe::data,nullptr,nullptr,Probe::wake,&p);
    CHECK(p.scheduler && ores_native_actor_scheduler_configure_timers(p.scheduler,4));
    p.actor=ores_native_actor_scheduler_spawn(p.scheduler,0);
    CHECK(p.actor.generation && ores_native_actor_scheduler_send(p.scheduler,p.actor,1));
    CHECK(p.armed.try_acquire_for(10s));
    CHECK(p.channel->try_write(42));
    CHECK(p.done.try_acquire_for(10s));
    CHECK(ores_native_actor_scheduler_drain(p.scheduler));
    CHECK(ores_native_actor_scheduler_wakes_completed(p.scheduler)==p.turns);
    CHECK(!ores_native_actor_scheduler_outstanding_wake_loans(p.scheduler,p.actor));
    CHECK(!p.channel->pending_readers() && !p.channel->size());
    auto fired=ores_native_actor_scheduler_timers_fired(p.scheduler);
    ores_native_actor_scheduler_retire(p.scheduler);
    CHECK(ores_native_actor_scheduler_drain(p.scheduler));
    CHECK(ores_native_actor_scheduler_try_destroy(p.scheduler));
    std::printf("NATIVE_DYNAMIC_SCHEDULER_PASS wakes=%llu timers=%llu\n",
        static_cast<unsigned long long>(p.turns),static_cast<unsigned long long>(fired));
}
