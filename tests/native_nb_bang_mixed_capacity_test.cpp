#include "NativeSelectableI64Channel.hpp"
#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>
#include <vector>
using A=oreslang::runtime::NativeSelectableI64Channel<2,3>;
using B=oreslang::runtime::NativeSelectableI64Channel<5,7>;
template<class S,class D> static auto transfer(S& s,D& d){
    typename S::NotificationBatch x;typename D::NotificationBatch y;
    auto result=S::try_transfer_deferred(s,d,x,y);x.dispatch();y.dispatch();return result;
}
int main(){
    {
        A a;B b;
        assert(a.try_write(11)&&a.try_write(22));
        for(int i=0;i<5;i++)assert(b.try_write(i));
        assert(transfer(a,b)==A::TransferStatus::DestinationFull);assert(a.size()==2);
        for(int i=0;i<5;i++)assert(b.try_read()==i);
        assert(transfer(a,b)==A::TransferStatus::Transferred);
        assert(transfer(a,b)==A::TransferStatus::Transferred);
        assert(b.try_read()==11&&b.try_read()==22);
        assert(b.try_write(33)&&b.try_write(44)&&b.try_write(55));
        assert(transfer(b,a)==B::TransferStatus::Transferred);
        assert(transfer(b,a)==B::TransferStatus::Transferred);
        assert(transfer(b,a)==B::TransferStatus::DestinationFull);
        assert(a.try_read()==33&&a.try_read()==44);assert(b.try_read()==55);
        assert(a.close());assert(transfer(a,b)==A::TransferStatus::SourceEof);assert(!b.closed());
    }
    {
        A a;B b;assert(a.try_write(1)&&a.try_write(2));int calls=0;
        auto w=a.subscribe_writable([&](const A::Subscription&){assert(a.size()==1&&b.size()==1);++calls;});
        auto r=b.subscribe_readable([&](const B::Subscription&){assert(a.size()==1&&b.size()==1);++calls;});
        A::NotificationBatch x;B::NotificationBatch y;
        assert(A::try_transfer_deferred(a,b,x,y)==A::TransferStatus::Transferred);
        assert(calls==0);x.dispatch();y.dispatch();assert(calls==2);w.close();r.close();
    }
    for(int round=0;round<40;round++){
        A a;B b;assert(a.try_write(1)&&a.try_write(2));assert(b.try_write(3)&&b.try_write(4)&&b.try_write(5));
        std::atomic<bool> go{false};
        std::thread t([&]{while(!go.load(std::memory_order_acquire))std::this_thread::yield();for(int i=0;i<1000;i++)(void)transfer(a,b);});
        std::thread u([&]{while(!go.load(std::memory_order_acquire))std::this_thread::yield();for(int i=0;i<1000;i++)(void)transfer(b,a);});
        go.store(true,std::memory_order_release);t.join();u.join();
        std::vector<std::int64_t> v;while(auto x=a.try_read())v.push_back(*x);while(auto x=b.try_read())v.push_back(*x);
        std::sort(v.begin(),v.end());assert((v==std::vector<std::int64_t>{1,2,3,4,5}));
    }
    std::cout<<"mixed capacity: 80000 opposing attempts passed\n";
}
