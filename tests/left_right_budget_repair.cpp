#include "OwnedVersionedLeftRightSnapshotV1.h"
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <thread>

using Value=std::array<std::uint64_t,4>;
using Store=oreslang::OwnedVersionedLeftRightSnapshotV1<Value,4>;
void require(bool v){if(!v)std::abort();}
Value value(std::uint64_t n){return {n,~n,n,~n};}
int main(){
    Store s(value(0));
    Store::ReadStatus status;
    require(!s.try_read_detailed(4,status)&&status==Store::ReadStatus::invalid_slot);
    auto a=s.try_read_detailed(3,status);require(a.has_value()&&status==Store::ReadStatus::read);
    require(s.try_publish_if(*a,value(1))==Store::Publish::published);
    require(s.try_step_budgeted(0)==Store::BudgetStep::pending);
    require(s.try_step_budgeted(1)==Store::BudgetStep::pending);
    require(s.try_step_budgeted(2)==Store::BudgetStep::pending);
    auto b=s.try_read(3);require(b&&b->revision()==1&&b->value()==value(1));
    require(s.try_publish_if(*b,value(2))==Store::Publish::repair_pending);
    require(s.try_step_budgeted(1)==Store::BudgetStep::repaired);
    require(s.try_step_budgeted(0)==Store::BudgetStep::idle);
    require(s.try_publish_if(*b,value(2))==Store::Publish::published);
    require(s.try_step()==Store::Step::repaired);
    require(a->value()==value(0));
    require(s.try_publish_if(*a,value(9))==Store::Publish::stale);
    Store foreign(value(0));require(foreign.try_publish_if(*a,value(1))==Store::Publish::foreign);
    Store racing(value(0));
    constexpr std::uint64_t count=10000;
    std::atomic<bool> done{false};
    std::atomic<unsigned> ready{0};
    auto read=[&](unsigned slot){
        ++ready;std::uint64_t last=0;
        do {
            Store::ReadStatus reason;
            auto r=racing.try_read_detailed(slot,reason);
            if(!r){require(reason==Store::ReadStatus::busy);std::this_thread::yield();continue;}
            require(reason==Store::ReadStatus::read&&r->revision()>=last&&r->value()==value(r->revision()));
            last=r->revision();
        } while(!done.load());
    };
    std::thread r0(read,0),r1(read,1),r2(read,0);
    std::thread helper([&]{
        ++ready;
        while(!done.load()){
            racing.try_step_budgeted(1);
            std::this_thread::yield();
        }
    });
    while(ready.load()!=4)std::this_thread::yield();
    for(std::uint64_t n=1;n<=count;++n){
        for(;;){
            auto t=racing.try_read(3);require(t&&t->revision()==n-1);
            auto p=racing.try_publish_if(*t,value(n));
            if(p==Store::Publish::published)break;
            require(p==Store::Publish::busy||p==Store::Publish::repair_pending);
            racing.try_step_budgeted(1);
            std::this_thread::yield();
        }
    }
    done.store(true);r0.join();r1.join();r2.join();helper.join();
    auto end=racing.try_read(3);require(end&&end->revision()==count&&end->value()==value(count));
    auto last=racing.try_step();require(last==Store::Step::repaired||last==Store::Step::idle);
    std::cout<<"NATIVE_READ_ADMISSION_PASS publications=10000 slots=4\n";
}
