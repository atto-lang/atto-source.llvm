#pragma once
#include "NativeActorScheduler.h"
#include "OwnedVersionedLeftRightSnapshotV1.h"
#include <array>
#include <memory>
#include <stdexcept>

namespace oreslang {
// HOST_ONLY caller-driven debug scheduler adapter. Registration and driver
// are single owner; stores may have concurrent readers/writers. No guest
// authority, worker-pool wiring, idle wake source or RT time bound.
class NativeMetadataMaintenanceV1 final {
    struct Entry { std::shared_ptr<void> store; void(*step)(void*) noexcept=nullptr; };
    std::array<Entry,4> entries_{};
    struct Identity {};
    static inline thread_local std::shared_ptr<const Identity> carrier_;
    static std::shared_ptr<const Identity> bind(){
        if(!carrier_)carrier_=std::make_shared<Identity>();
        return carrier_;
    }
    const std::shared_ptr<const Identity> owner_=bind();
    std::size_t cursor_=0;
    bool running_=false;
    void require_owner() const {
        if(owner_!=carrier_||running_)
            throw std::logic_error("maintenance owner or active driver");
    }
    void step() noexcept {
        for(std::size_t n=0;n<entries_.size();++n){
            auto i=cursor_;cursor_=(i+1)%entries_.size();
            auto& e=entries_[i];
            if(e.store){e.step(e.store.get());return;}
        }
    }
    struct Driver {
        NativeMetadataMaintenanceV1& self;
        void(*after)(void*) noexcept;
        void* context;
    };
    static void after_turn(void* raw) noexcept {
        auto& d=*static_cast<Driver*>(raw);
        d.self.step();
        if(d.after)d.after(d.context);
    }
public:
    NativeMetadataMaintenanceV1()=default;
    NativeMetadataMaintenanceV1(const NativeMetadataMaintenanceV1&)=delete;
    NativeMetadataMaintenanceV1& operator=(const NativeMetadataMaintenanceV1&)=delete;
    template<class T,std::size_t N>
    void attach(std::size_t slot,std::shared_ptr<OwnedVersionedLeftRightSnapshotV1<T,N>> store){
        require_owner();
        if(slot>=entries_.size()||!store||entries_[slot].store)
            throw std::invalid_argument("maintenance registration denied");
        auto& e=entries_[slot];e.store=std::move(store);
        e.step=[](void* p) noexcept {
            using Store=OwnedVersionedLeftRightSnapshotV1<T,N>;
            (void)static_cast<Store*>(p)->try_step_budgeted(1);
        };
    }
    void detach(std::size_t slot){
        require_owner();
        if(slot>=entries_.size())throw std::invalid_argument("maintenance slot");
        entries_[slot]={};
    }
    // Scheduler owns physical caller identity and retirement admission.
    // One separate host allowance after each completed turn. Callback must
    // be noexcept, must not destroy the adapter/scheduler or wait on work
    // remaining in this scheduler, and may request normal retirement.
    bool run(OresNativeActorScheduler* scheduler,void(*after)(void*) noexcept=nullptr,void* context=nullptr){
        require_owner();
        if(!scheduler)return false;
        running_=true;
        struct Exit{bool& running;~Exit(){running=false;}} exit{running_};
        Driver driver{*this,after,context};
        return ores_native_actor_scheduler_run_on_caller(scheduler,after_turn,&driver)!=0;
    }
};
} // namespace oreslang
