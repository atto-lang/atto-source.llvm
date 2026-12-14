#include "oreslang/runtime/NativeSelectableI64Channel.hpp"
#include <cassert>
#include <iostream>
#include <memory>
#include <stdexcept>

using Channel = oreslang::runtime::NativeSelectableI64Channel<2>;

struct ReentrantCopy {
    Channel* channel;
    int* copies;
    int* calls;
    ReentrantCopy(Channel* c,int* n,int* f):channel(c),copies(n),calls(f){}
    ReentrantCopy(const ReentrantCopy& other):channel(other.channel),copies(other.copies),calls(other.calls){
        (void)channel->size(); // deadlocks if copied under channel mutex
        ++*copies;
    }
    void operator()(const Channel::Subscription&) const {++*calls;}
};

int main(){
    {
        Channel c;int copies=0,calls=0;
        auto sub=c.subscribe_readable(ReentrantCopy(&c,&copies,&calls));
        const int initial=copies;
        assert(c.try_write(7));
        assert(copies==initial+1&&calls==1&&c.size()==1);
        assert(sub.close());
    }
    {
        Channel c;int retired=0;
        auto target=std::shared_ptr<int>(new int(1),[&](int* p){delete p;(void)c.size();++retired;});
        auto sub=c.subscribe_readable([hold=target](const auto&){});
        target.reset();assert(retired==0);
        assert(sub.close());assert(retired==1);
    }
    {
        Channel c;int retired=0;
        assert(c.try_write(9));
        auto target=std::shared_ptr<int>(new int(1),[&](int* p){delete p;(void)c.size();++retired;});
        auto sub=c.subscribe_readable([hold=target](const auto&){});
        target.reset();
        Channel::ReadResult r;Channel::NotificationBatch batch;
        assert(c.try_commit_read(sub,r,batch)&&r.value==9);
        assert(retired==0&&!batch.empty()); // winning target stays alive until publication
        Channel::NotificationBatch moved(std::move(batch));
        assert(batch.empty()&&!moved.empty());
        moved.dispatch();assert(retired==1&&moved.empty());
        assert(!sub.close());
    }
    {
        Channel c;int retired=0;
        auto target=std::shared_ptr<int>(new int(1),[&](int* p){delete p;(void)c.size();++retired;});
        auto sub=c.subscribe_writable([hold=target](const auto&){});
        target.reset();Channel::WriteStatus result;Channel::NotificationBatch batch;
        assert(c.try_commit_write(sub,4,result,batch)&&result==Channel::WriteStatus::Written);
        assert(retired==0&&!batch.empty());batch.dispatch();assert(retired==1);
    }
    std::cout<<"NATIVE_CALLBACK_FENCE_PASS\n";
}
