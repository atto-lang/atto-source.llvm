#include "OwnerCompletionInbox.hpp"
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
using namespace oreslang::runtime;
static void check(bool ok){if(!ok)std::abort();}
int main(){
    using One=OwnerCompletionInbox<1>;
    One one;
    check(one.try_post({0,1,0})==One::Post::invalid);
    check(one.try_post({1,0,0})==One::Post::invalid);
    check(one.try_post({1,1,7})==One::Post::accepted);
    check(one.try_post({1,2,8})==One::Post::full);
    std::thread foreign([&]{check(one.try_drain_one([](auto){check(false);})==One::Drain::foreign);});
    foreign.join();
    check(one.try_drain_one([&](auto r){
        check(r.ticket==1&&r.generation==1&&r.value==7);
        check(one.try_post({1,2,8})==One::Post::full);
        check(one.try_drain_one([](auto){check(false);})==One::Drain::busy);
    })==One::Drain::ran);
    check(one.try_post({1,2,8})==One::Post::accepted);
    try{one.try_drain_one([](auto){throw std::runtime_error("consumer");});check(false);}
    catch(const std::runtime_error&){}
    check(one.try_post({1,3,9})==One::Post::accepted);
    std::atomic<bool> entered{false},sealed{false};
    std::thread closer([&]{
        while(!entered.load(std::memory_order_acquire))std::this_thread::yield();
        while(one.try_seal()==One::Seal::busy)std::this_thread::yield();
        check(one.try_status()==One::Status::pending);
        check(one.try_post({1,4,10})==One::Post::sealed);
        sealed.store(true,std::memory_order_release);
    });
    check(one.try_drain_one([&](auto r){
        check(r.generation==3);
        entered.store(true,std::memory_order_release);
        while(!sealed.load(std::memory_order_acquire))std::this_thread::yield();
        check(one.try_status()==One::Status::pending);
    })==One::Drain::ran);
    closer.join();check(one.try_status()==One::Status::drained);
    check(one.try_drain_one([](auto){check(false);})==One::Drain::empty);
    using Inbox=OwnerCompletionInbox<8>;
    Inbox inbox;
    constexpr unsigned producers=4,each=5000;
    std::vector<std::thread> threads;
    for(unsigned p=0;p<producers;++p)threads.emplace_back([&,p]{
        for(unsigned i=1;i<=each;++i){
            for(;;){
                auto result=inbox.try_post({p+1,i,i*3u});
                if(result==Inbox::Post::accepted)break;
                check(result==Inbox::Post::busy||result==Inbox::Post::full);
                std::this_thread::yield();
            }
        }
    });
    unsigned seen[producers]{},total=0;
    while(total<producers*each){
        auto result=inbox.try_drain_one([&](auto r){
            check(r.ticket>=1&&r.ticket<=producers);
            check(r.generation==++seen[r.ticket-1]);
            check(r.value==3*r.generation);++total;
        });
        check(result!=Inbox::Drain::foreign);
        if(result!=Inbox::Drain::ran)std::this_thread::yield();
    }
    for(auto& t:threads)t.join();
    for(auto count:seen)check(count==each);
    check(inbox.try_seal()==Inbox::Seal::sealed);
    check(inbox.try_status()==Inbox::Status::drained);
    std::cout<<"OWNER_INBOX_PASS "<<total<<" records; capacity, foreign drain, nested drain, throw, seal and FIFO checked\n";
}
