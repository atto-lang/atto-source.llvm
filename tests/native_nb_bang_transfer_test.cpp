#include "NativeSelectableI64Channel.hpp"
#include <atomic>
#include <cassert>
#include <iostream>
#include <thread>
#include <vector>
using C = oreslang::runtime::NativeSelectableI64Channel<4>;
using S = C::TransferStatus;
static S transfer(C& a, C& b) {
    C::NotificationBatch x,y;
    auto status=C::try_transfer_deferred(a,b,x,y);
    x.dispatch();y.dispatch();return status;
}
int main() {
    {
        C a,b;
        assert(transfer(a,b)==S::SourceEmpty);
        assert(a.try_write(11));assert(a.try_write(22));
        for(int i=0;i<4;i++)assert(b.try_write(i));
        assert(transfer(a,b)==S::DestinationFull);assert(a.size()==2);
        for(int i=0;i<4;i++)assert(b.try_read()==i);
        assert(transfer(a,b)==S::Transferred);assert(transfer(a,b)==S::Transferred);
        assert(b.try_read()==11);assert(b.try_read()==22);assert(!b.try_read());
        assert(a.close());assert(transfer(a,b)==S::SourceEof);assert(!b.closed());
    }
    {
        C a,b;assert(a.try_write(8));assert(b.close());
        assert(transfer(a,b)==S::DestinationClosed);assert(a.try_read()==8);
        C::NotificationBatch x,y;
        bool caught=false;try{C::try_transfer_deferred(a,a,x,y);}catch(const std::invalid_argument&){caught=true;}assert(caught);
        caught=false;try{C::try_transfer_deferred(a,b,x,x);}catch(const std::invalid_argument&){caught=true;}assert(caught);
    }
    {
        C a,b;for(int i=0;i<4;i++)assert(a.try_write(i+10));
        int calls=0;
        auto w=a.subscribe_writable([&](const C::Subscription&){assert(a.size()==3);assert(b.size()==1);++calls;});
        auto r=b.subscribe_readable([&](const C::Subscription&){assert(a.size()==3);assert(b.size()==1);++calls;});
        C::NotificationBatch x,y;
        assert(C::try_transfer_deferred(a,b,x,y)==S::Transferred);assert(calls==0);
        assert(a.size()==3&&b.size()==1);x.dispatch();y.dispatch();assert(calls==2);
        x.dispatch();y.dispatch();assert(calls==2);w.close();r.close();assert(b.try_read()==10);
    }
    for(int round=0;round<40;round++){
        C a,b;assert(a.try_write(1));assert(a.try_write(2));assert(b.try_write(3));assert(b.try_write(4));
        std::atomic<bool> start{false};
        auto run=[&](C& x,C& y){while(!start.load(std::memory_order_acquire))std::this_thread::yield();for(int i=0;i<1000;i++)(void)transfer(x,y);};
        std::thread t(run,std::ref(a),std::ref(b)),u(run,std::ref(b),std::ref(a));
        start.store(true,std::memory_order_release);t.join();u.join();
        std::vector<std::int64_t> values;while(auto v=a.try_read())values.push_back(*v);while(auto v=b.try_read())values.push_back(*v);
        std::sort(values.begin(),values.end());assert((values==std::vector<std::int64_t>{1,2,3,4}));
    }
    std::cout<<"native_nb_bang_transfer: 40 x 2000 opposing transfer attempts passed\n";
}
