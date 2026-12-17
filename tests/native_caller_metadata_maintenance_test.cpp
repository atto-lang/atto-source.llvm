#include "oreslang/runtime/NativeMetadataMaintenanceV1.h"
#include <cstdlib>
#include <cstdio>
#include <thread>
#define CHECK(x) do {if(!(x))std::abort();}while(0)
using Store=oreslang::OwnedVersionedLeftRightSnapshotV1<std::uint64_t,2>;
using Maintenance=oreslang::NativeMetadataMaintenanceV1;
struct Context {
    OresNativeActorScheduler* scheduler=nullptr;
    std::shared_ptr<Store> a=std::make_shared<Store>(0),b=std::make_shared<Store>(0);
    Maintenance maintenance;
    unsigned turns=0,hooks=0;
};
static void message(void* raw,size_t actor,uint64_t value){
    auto& c=*static_cast<Context*>(raw);
    CHECK(actor==0&&value==42&&ores_native_actor_scheduler_is_current_carrier(c.scheduler));
    ++c.turns;
}
static void after(void* raw) noexcept {
    auto& c=*static_cast<Context*>(raw);
    CHECK(!ores_native_actor_scheduler_is_current_carrier(c.scheduler));
    CHECK(++c.hooks==c.turns);
    bool rejected=false;try{c.maintenance.detach(0);}catch(const std::logic_error&){rejected=true;}
    CHECK(rejected);
    if(c.hooks==1||c.hooks==2){
        CHECK(c.a->try_publish_if(*c.a->try_read(0),2)==Store::Publish::repair_pending);
        CHECK(c.b->try_publish_if(*c.b->try_read(0),2)==Store::Publish::repair_pending);
    }else if(c.hooks==3){
        CHECK(c.a->try_publish_if(*c.a->try_read(0),2)==Store::Publish::published);
        CHECK(c.b->try_publish_if(*c.b->try_read(0),2)==Store::Publish::repair_pending);
    }else if(c.hooks==4){
        CHECK(c.b->try_publish_if(*c.b->try_read(0),2)==Store::Publish::published);
        ores_native_actor_scheduler_retire(c.scheduler);
    }else std::abort();
}
int main(){
    Context c;
    CHECK(c.a->try_publish_if(*c.a->try_read(0),1)==Store::Publish::published);
    CHECK(c.b->try_publish_if(*c.b->try_read(0),1)==Store::Publish::published);
    c.maintenance.attach(0,c.a);c.maintenance.attach(3,c.b);
    OresNativeActorSchedulerOptions options{};
    options.actor_count=1;options.per_actor_capacity=4;options.workers=1;
    options.on_message=message;options.ctx=&c;
    options.lock_protocol=ORES_NATIVE_SCHEDULER_LOCK_THROUGHPUT;
    c.scheduler=ores_native_actor_scheduler_open_on_caller(&options);CHECK(c.scheduler);
    auto actor=ores_native_actor_scheduler_spawn(c.scheduler,0);CHECK(actor.scheduler_domain);
    for(unsigned i=0;i<4;++i)CHECK(ores_native_actor_scheduler_send(c.scheduler,actor,42));
    std::thread foreign([&]{bool rejected=false;try{c.maintenance.run(c.scheduler);}catch(const std::logic_error&){rejected=true;}CHECK(rejected);});
    foreign.join();CHECK(c.turns==0);
    CHECK(c.maintenance.run(c.scheduler,after,&c));
    CHECK(c.turns==4&&c.hooks==4&&ores_native_actor_scheduler_completed(c.scheduler)==4);
    CHECK(ores_native_actor_scheduler_try_destroy(c.scheduler));
    std::weak_ptr<Store> weak=c.a;c.a.reset();CHECK(!weak.expired());c.maintenance.detach(0);CHECK(weak.expired());
    c.maintenance.detach(3);
    std::unique_ptr<Maintenance> orphan;
    std::thread creator([&]{orphan=std::make_unique<Maintenance>();});creator.join();
    for(unsigned i=0;i<64;++i){std::thread replacement([&]{bool rejected=false;try{orphan->attach(0,c.b);}catch(const std::logic_error&){rejected=true;}CHECK(rejected);});replacement.join();}
    std::puts("LLVM_CALLER_METADATA_MAINTENANCE_PASS");
}
