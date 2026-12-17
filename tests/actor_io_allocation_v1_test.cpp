#include "ActorIoExecutionV1.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <new>
#include <type_traits>
#include <thread>
using namespace atto::host;
using namespace std::chrono_literals;
constexpr std::size_t extent=123457;
static std::atomic<bool> arm{false},entered{false},proceed{false},fail{false};
void* operator new(std::size_t n){
    if(n==extent&&arm.exchange(false)){
        entered=true;
        while(!proceed.load())std::this_thread::yield();
        if(fail.load())throw std::bad_alloc();
    }
    if(auto* p=std::malloc(n?n:1))return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {std::free(p);}
void operator delete(void* p,std::size_t) noexcept {std::free(p);}
void check(bool b){if(!b)throw std::logic_error("allocation invariant");}
template<class T,class=void>struct resizable:std::false_type{};
template<class T>struct resizable<T,std::void_t<decltype(std::declval<T&>().resize(1))>>:std::true_type{};
static_assert(!resizable<ActorIoExecutionV1::BufferView>::value);
static_assert(!std::is_copy_constructible_v<ActorIoExecutionV1::BufferView>);
int main(){
    for(unsigned i=0;i<128;++i){
        ActorRetirementLedgerV1 ledger(3,extent);auto h=ledger.begin_handler();
        arm=true;entered=false;proceed=false;fail=i%2==1;
        auto allocate=std::async(std::launch::async,[&]{
            try{return std::make_unique<ActorIoExecutionV1>(ledger,h,ActorIoExecutionV1::AllocateBuffer{},extent);}
            catch(const std::bad_alloc&){return std::unique_ptr<ActorIoExecutionV1>{};}
        });
        const auto deadline=std::chrono::steady_clock::now()+5s;
        while(!entered&&std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
        if(!entered){proceed=true;throw std::runtime_error("allocation hook absent");}
        auto observe=std::async(std::launch::async,[&]{
            check(ledger.io_budget().used==extent&&ledger.stats().io==1);
            auto debt=ledger.retirement_debt();
            check(debt.allocating==1&&debt.io==0&&debt.handlers==1&&debt.free==1&&debt.used_bytes==extent&&!debt.can_retire());
            bool denied=false;try{ledger.launch_io(h,1);}catch(const std::logic_error& e){denied=std::string(e.what())=="byte full";}check(denied);
            ledger.close();ledger.finish_handler(h);check(!ledger.try_retire());
        });
        const bool responsive=observe.wait_for(5s)==std::future_status::ready;
        proceed=true;auto worker=allocate.get();observe.get();check(responsive);
        if(fail){check(!worker&&ledger.io_budget().used==0&&ledger.stats().io==0&&ledger.try_retire());}
        else{
            check(worker&&ledger.io_budget().used==extent&&!ledger.try_retire());
            auto done=worker->run([](auto& view){check(view.size()==extent);view[0]=7;bool denied=false;try{view[extent]=9;}catch(const std::out_of_range&){denied=true;}check(denied);});
            check(!done.error&&done.buffer.size()==extent&&done.buffer[0]==7);
            ledger.start_callback(done.ticket);ledger.finish_handler(done.ticket);check(ledger.try_retire()&&ledger.io_budget().used==0);
        }
    }
    std::cout<<"ALLOCATION_TRANSACTION_PASS|success=64|rollback=64|fixed_view=yes\n";
}
