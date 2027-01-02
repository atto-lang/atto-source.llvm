// Internal ABI for trusted compiler output. One owner, no external producers.
#include "oreslang/runtime/NativeDynamicI64ReadPlan.hpp"
#include <iostream>
#include "oreslang/runtime/NativeDynamicSelectPark.hpp"
#include <string_view>
#include <exception>
#include <map>
#include <functional>

namespace {
using I=std::int64_t;
using Plan=oreslang::runtime::NativeDynamicI64ReadPlan<256,64>;
using Ch=Plan::Channel;
using Source=std::shared_ptr<Ch>;
struct Root;
using Projection=I(*)(Root*,I);
using Table=std::map<I,Projection>;
struct Definition {
    explicit Definition(const std::shared_ptr<Plan::Lane>& lane) : plan(lane) {}
    Plan plan;
    std::map<I,Table> versions{{0,{}}};
};
struct Ticket {
    Definition* owner;
    Plan::Handle wait;
    std::optional<I> value;
    const Plan::Result& receipt() const {
        if (!wait->result()) throw std::runtime_error("missing receipt");
        return *wait->result();
    }
};
using Resume=I(*)(Root*,I);
struct Root {
    Resume resume=nullptr;
    I joining=0;

    std::shared_ptr<Plan::Lane> lane=std::make_shared<Plan::Lane>();
    std::map<I,Source> channels;
    std::map<I,Definition> plans;
    std::map<I,I> locals;
    std::map<I,Plan::ArmHandle> handles;
    std::vector<Ticket> waits;
    std::size_t outstanding=0;
    std::vector<std::function<void(Plan&,Table&)>> edits;
    // A receive can free capacity for a prior send and conversely. Finish
    // each cascade before the next guest instruction, including cancellation.
    void drain() {
        bool progress;
        do {
            progress=false;
            for (auto& t:waits) if (t.wait->pending() && t.wait->notified()) {
                t.wait->pump();
                progress |= !t.wait->pending();
            }
        } while (progress);
    }
};
}
extern "C" {
I at_load(Root* r,I slot) { return r->locals.at(slot); }
I at_store(Root* r,I slot,I value) { return r->locals[slot]=value; }
I at_channel(Root* r,I slot,I capacity) {
    r->channels.emplace(slot,capacity==0 ? std::make_shared<Ch>(r->lane) : std::make_shared<Ch>(capacity));
    return slot;
}
I at_plan(Root* r,I slot) { r->plans.try_emplace(slot,r->lane); return slot; }
I at_write(Root* r,I slot,I value) {
    auto& channel=r->channels.at(slot);
    if (channel->domain()) {
        // An immediate write uses the same two-arbiter protocol. Dropping
        // the temporary wait revokes an unmatched offer before unwinding.
        Plan sender(r->lane);
        sender.put_write(0,channel,value);
        auto w=sender.select();
        if (!w->result() || w->result()->write!=Ch::WriteStatus::Written)
            throw std::runtime_error("E_LIVE_WRITE_WOULD_BLOCK");
    } else if (!channel->try_write(value)) throw std::runtime_error("E_LIVE_WRITE_WOULD_BLOCK");
    r->drain(); return 0;
}
I at_put(Root* r,I k,I slot,Projection project) {
    r->edits.push_back([=](Plan& p,Table& m){p.put(k,r->channels.at(slot)); m[k]=project;});
    return 0;
}
I at_group(Root* r,I k,I q,I n,const I* ids,Projection project) {
    if (!ids || n<2 || n>64 || q<1 || q>n) throw std::logic_error("group shape");
    std::vector<Source> sources;
    sources.reserve(n);
    for (I i=0;i<n;++i) sources.push_back(r->channels.at(ids[i]));
    r->edits.push_back([sources=std::move(sources),k,q,project](Plan& p,Table& m){
        p.put_group(k,sources,q);
        m[k]=project;
    });
    return 0;
}
I at_handle(Root* r,I slot,I plan,I key) {
    auto handle=r->plans.at(plan).plan.arm_handle(key);
    if (!handle) throw std::logic_error("missing arm");
    r->handles.emplace(slot,std::move(handle));
    return slot;
}
I at_remove_arm(Root* r,I slot) {
    r->edits.push_back([handle=r->handles.at(slot)](Plan& p,Table& m){
        if (p.remove_arm(handle)) m.erase(*handle);
    });
    return 0;
}
I at_after(Root* r,I k,I ms) {
    r->edits.push_back([=](Plan& p,Table& m){p.put_after(k,ms); m.erase(k);});
    return 0;
}
I at_send(Root* r,I k,I slot,I value) {
    r->edits.push_back([=](Plan& p,Table& m){p.put_write(k,r->channels.at(slot),value); m.erase(k);});
    return 0;
}
I at_remove(Root* r,I k) {
    r->edits.push_back([=](Plan& p,Table& m){p.remove(k); m.erase(k);}); return 0;
}
I at_clear(Root* r) {
    r->edits.push_back([](Plan& p,Table& m){p.clear(); m.clear();}); return 0;
}
I at_enable(Root* r,I k) {
    r->edits.push_back([=](Plan& p,Table&){p.enable(k);}); return 0;
}
I at_disable(Root* r,I k) {
    r->edits.push_back([=](Plan& p,Table&){p.disable(k);}); return 0;
}
I at_publish(Root* r,I slot) {
    auto& d=r->plans.at(slot);
    // Reserve projection metadata before eager commitment can consume input.
    const auto old=d.plan.version();
    auto [slot_it,fresh]=d.versions.try_emplace(old+1,d.versions.at(old));
    if (!fresh) throw std::logic_error("duplicate projection generation");
    try {
        if (!d.plan.edit([&](Plan& p){for (auto& edit:r->edits) edit(p,slot_it->second);}))
            d.versions.erase(slot_it);
    } catch (...) {
        if (d.plan.version()==old) d.versions.erase(slot_it);
        throw;
    }
    r->edits.clear(); r->drain(); return 0;
}
I at_start(Root* r,I slot,I live) {
    auto& d=r->plans.at(slot);
    // Reserve a continuation before permitting any eager commit.
    if (r->outstanding>=64) throw std::runtime_error("selection continuation capacity");
    ++r->outstanding;
    auto w=live ? d.plan.select_live() : d.plan.select();
    r->waits.push_back({&d,w,{}});
    r->drain(); return r->waits.size()-1;
}
I at_cancel(Root* r,I i) { return r->waits.at(i).wait->cancel(); }
I at_suspend(Root* r,I i,Resume resume) {
    r->joining=i;
    r->resume=resume;
    return 0;
}
I at_join(Root* r,I i) {
    auto& t=r->waits.at(i);
    if (t.wait->exhausted() || t.wait->policy_error()) throw std::runtime_error("selection exhausted");
    if (!t.wait->result()) throw std::runtime_error("E_SELECT_CANCELLED");
    --r->outstanding;
    const auto& result=t.receipt();
    const auto& m=t.owner->versions.at(result.version);
    if (auto it=m.find(result.key); it!=m.end() && it->second) t.value=it->second(r,i);
    return i;
}
I at_key(Root* r,I i) { return r->waits.at(i).receipt().key; }
I at_index(Root* r,I i) { return r->waits.at(i).receipt().index; }
I at_version(Root* r,I i) { return r->waits.at(i).receipt().version; }
I at_value(Root* r,I i) {
    auto& t=r->waits.at(i);
    if (t.value) return *t.value;
    const auto& v=t.receipt().read;
    if (v.status!=Ch::ReadStatus::Value) throw std::runtime_error("E_SELECTION_NO_VALUE");
    return v.value;
}
I at_part(Root* r,I i,I rank,I value) {
    auto& t=r->waits.at(i);
    const auto& v=t.receipt();
    if (t.value || rank<0 || std::size_t(rank)>=v.count) throw std::runtime_error("E_SELECTION_MISSING_PART");
    return value?v.parts[rank].value:I(v.parts[rank].index);
}
I at_selected(Root* r,I i,I ordinal) { return r->waits.at(i).receipt().member(ordinal).has_value(); }
I at_member(Root* r,I i,I ordinal,I boolean) {
    const auto& v=r->waits.at(i).receipt();
    I raw=v.count ? std::get<I>(v.member(ordinal).value()) : at_value(r,i);
    if (boolean && raw!=0 && raw!=1) throw std::runtime_error("invalid bool");
    return raw;
}
I at_add(Root*,I a,I b) {
    I v; if (__builtin_add_overflow(a,b,&v)) throw std::overflow_error("E_I64_OVERFLOW"); return v;
}
I at_sub(Root*,I a,I b) {
    I v; if (__builtin_sub_overflow(a,b,&v)) throw std::overflow_error("E_I64_OVERFLOW"); return v;
}
I at_guest(Root*);
}

namespace {
struct Driver {
    Root root;
    OresNativeActorScheduler* scheduler{};
    OresNativeActorRef actor{};
    OresNativeRetainedDataTicket retained{};
    bool stop_on_park=false, stopped=false;
    std::exception_ptr error;
    I result=0;
    std::size_t parked=0;
    std::uint64_t generation=0, descriptor=0;

    // This profile has no external producers. Keep earlier sibling timers
    // moving while awaiting a later deadline, preserving creation-order drain.
    void run(bool initial) {
        if (initial) result=at_guest(&root);
        while (root.resume) {
            root.drain();
            const I index=root.joining;
            auto& t=root.waits.at(index);
            if (t.wait->pending()) {
                auto delay=t.wait->delay_ms();
                if (!delay) throw std::runtime_error("E_LIVE_SELECT_NO_PRODUCER");
                parked=index;
                for (std::size_t i=0;i<root.waits.size();++i)
                    if (auto d=root.waits[i].wait->delay_ms(); d && *d<*delay) {
                        parked=i;
                        delay=d;
                    }
                auto& next=root.waits[parked];
                descriptor=next.owner->plan.version();
                if (!++generation || !oreslang::runtime::park_dynamic_select(
                        *next.wait,scheduler,actor,parked+1,generation,1,descriptor))
                    throw std::runtime_error("E_SELECT_PARK");
                return;
            }
            auto resume=root.resume;
            root.resume=nullptr;
            result=resume(&root,at_join(&root,index));
        }
        finish();
    }
    void clear_frame() {
        root.resume=nullptr;
        for (auto& t:root.waits) t.wait->cancel();
        root.waits.clear();
        root.edits.clear();
        root.plans.clear();
        root.handles.clear();
        root.channels.clear();
        root.locals.clear();
    }
    void finish() {
        clear_frame();
        if (retained.execution_id &&
            !ores_native_actor_scheduler_complete_retained_data(scheduler,retained)) std::terminate();
    }
    static int cleanup(void* ctx,std::size_t,OresNativeRetainedDataTicket ticket) noexcept {
        auto& d=*static_cast<Driver*>(ctx);
        if (ticket.execution_id!=d.retained.execution_id ||
            !ores_native_actor_scheduler_is_current_retained_data(d.scheduler,ticket)) return 0;
        d.clear_frame();
        d.stopped=true;
        return 1;
    }
    static void start(void* ctx,std::size_t,std::uint64_t payload) noexcept {
        auto& d=*static_cast<Driver*>(ctx);
        try {
            if (payload!=1 || !ores_native_actor_scheduler_is_current_actor(d.scheduler,d.actor))
                throw std::logic_error("invalid select entry");
            d.run(true);
            if (d.root.resume) {
                // Retain the original DATA envelope only across an actual park.
                if (!ores_native_actor_scheduler_retain_current_data(d.scheduler,&d.retained))
                    throw std::runtime_error("E_SELECT_RETAIN");
                if (d.stop_on_park && !ores_native_actor_scheduler_stop_sealed(d.scheduler,d.actor))
                    std::terminate();
            }
        } catch (...) { d.error=std::current_exception(); d.finish(); }
    }
    static void wake(void* ctx,std::size_t,OresNativeWakeTicket ticket,OresNativeWakeOutcome outcome) noexcept {
        auto& d=*static_cast<Driver*>(ctx);
        try {
            if (d.stopped) return;
            if (outcome!=ORES_NATIVE_WAKE_READY || !d.root.resume ||
                !ores_native_actor_scheduler_is_current_retained_data(d.scheduler,d.retained) ||
                !ores_native_actor_scheduler_is_current_ready_wake(d.scheduler,ticket) ||
                ticket.continuation_slot!=d.parked+1 || ticket.continuation_generation!=d.generation ||
                ticket.code_generation!=1 || ticket.descriptor_generation!=d.descriptor)
                throw std::logic_error("invalid select resume");
            // Retire the old binding even if an early timer needs rearming.
            d.root.drain();
            auto& w=d.root.waits.at(d.parked).wait;
            if (w->pending()) w->pump();
            d.run(false);
        } catch (...) { d.error=std::current_exception(); d.finish(); }
    }
    I execute() {
        root.waits.reserve(256);
        scheduler=ores_native_actor_scheduler_open_with_wakes(1,2,1,start,nullptr,nullptr,wake,this);
        if (!scheduler) throw std::runtime_error("scheduler open");
        const bool configured=ores_native_actor_scheduler_configure_retained_cleanup(scheduler,cleanup);
        actor=ores_native_actor_scheduler_spawn(scheduler,0);
        const bool started=configured && actor.generation && ores_native_actor_scheduler_configure_timers(scheduler,4)
            && ores_native_actor_scheduler_send(scheduler,actor,1);
        if (!ores_native_actor_scheduler_drain(scheduler)) std::terminate();
        if (ores_native_actor_scheduler_retained_data_count(scheduler,actor) ||
            ores_native_actor_scheduler_outstanding_wake_loans(scheduler,actor)) std::terminate();
        ores_native_actor_scheduler_retire(scheduler);
        if (!ores_native_actor_scheduler_drain(scheduler) ||
            !ores_native_actor_scheduler_try_destroy(scheduler)) std::terminate();
        if (!started) throw std::runtime_error("scheduler admission");
        if (error) std::rethrow_exception(error);
        if (stopped) throw std::runtime_error("E_SELECT_STOPPED");
        return result;
    }
};
}
int main(int argc,char** argv) {
    try {
        Driver driver;
        driver.stop_on_park=argc==2 && std::string_view(argv[1])=="--stop-on-park";
        std::cout<<driver.execute()<<'\n'; }
    catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
