#include "oreslang/runtime/NativePolicyCombinationProbe.hpp"
#include <array>
#include <atomic>
#include <cassert>
#include <deque>
#include <iostream>
#include <thread>

using Channel = oreslang::runtime::NativeSelectableI64Channel<2>;
using Probe = oreslang::runtime::NativePolicyCombinationProbe<3, 3, 2>;
using Pair = oreslang::runtime::NativePolicyCombinationProbe<2, 3, 2>;
using Status = Channel::CombinationStatus;
using I = std::int64_t;
using oreslang::ReadyPolicyConfig;

int main() {
    {
        Channel a,b,c;
        Probe p({&a,&b,&c},3,{0,0,0,0,1});
        assert(a.try_write(11)&&b.try_write(22));
        assert(p.try_read(0).result.status==Status::Miss&&a.size()==1&&b.size()==1);
        assert(c.try_write(33));
        const auto r=p.try_read(0).result;
        assert(r.status==Status::Value&&r.count==3&&r.values[2]==33);
        assert(p.try_read(0).result.status==Status::Exhausted);
    }
    {
        Channel a,b,c;
        Probe p({&a,&b,&c},2,{1,10,0,0,0});
        for(auto* x:std::array<Channel*,3>{&a,&b,&c})assert(x->try_write(1)&&x->try_write(2));
        bool seen=false,reentry=false;
        auto sub=a.subscribe_writable([&](const auto&){
            seen=a.size()==1&&b.size()==1&&c.size()==2;
            try{(void)p.try_read(0);}catch(const std::logic_error&){reentry=true;}
        });
        auto r=p.try_read(0).result;
        assert(r.status==Status::Value&&r.count==2&&r.indices[0]==0&&r.indices[1]==1);
        assert(seen&&reentry&&sub.close());
        auto miss=p.try_read(9);assert(miss.result.status==Status::Miss&&miss.next_tick==10);
        assert(a.size()==1&&b.size()==1&&c.size()==2);
        assert(p.try_read(10).result.count==2);
    }
    {
        Channel a,b,c;
        a.close();c.try_write(42);
        Probe p({&a,&b,&c},1,{0,0,0,0,0});
        auto r=p.try_read(0).result;assert(r.status==Status::Value&&r.indices[0]==2&&r.values[0]==42);
        b.close();c.close();assert(p.try_read(0).result.status==Status::Exhausted);
        bool bad=false;try{Pair q({&a,&a},2,{0,0,0,0,0});}catch(const std::invalid_argument&){bad=true;}
        assert(bad);
    }
    // Target copies occur only at publication. A throwing copy on the later
    // endpoint cannot roll back the already committed group or its credit.
    {
        struct CopyBomb {
            bool* armed;
            int* calls;
            CopyBomb(bool* a,int* c):armed(a),calls(c){}
            CopyBomb(const CopyBomb& other):armed(other.armed),calls(other.calls){
                if(*armed)throw std::runtime_error("injected snapshot copy failure");
            }
            void operator()(const Channel::Subscription&) const {++*calls;}
        };
        Channel a,b;
        assert(a.try_write(1)&&a.try_write(2)&&b.try_write(3)&&b.try_write(4));
        bool armed=false;int first=0,second=0;
        auto sa=a.subscribe_writable([&](const auto&){++first;});
        auto sb=b.subscribe_writable(CopyBomb(&armed,&second));
        Pair p({&a,&b},2,{0,0,0,0,1});
        armed=true;
        auto result=p.try_read(0).result;
        assert(result.status==Status::Value&&result.count==2&&result.values[0]==1&&result.values[1]==3);
        assert(a.size()==1&&b.size()==1&&first==1&&second==0);
        assert(sa.active()&&!sb.active()&&b.has_notification_failure());
        assert(p.try_read(0).result.status==Status::Exhausted);
        assert(sa.close()&&!sb.close());
    }
    // Competing groups acquire the same channel locks in reverse source order.
    // Exactly one wins both values; the loser keeps its once credit.
    for(int race=0;race<128;race++){
        Channel a,b;assert(a.try_write(11)&&b.try_write(22));
        std::atomic<int> ready{0},done{0};std::atomic<bool> go{false},again{false};
        std::array<Pair::Result,2> first{},second{};
        auto drive=[&](std::size_t i){
            std::array<Channel*,2> endpoints=i==0?std::array<Channel*,2>{&a,&b}:std::array<Channel*,2>{&b,&a};
            Pair p(endpoints,2,{0,0,0,0,1});
            ready.fetch_add(1,std::memory_order_release);
            while(!go.load(std::memory_order_acquire))std::this_thread::yield();
            first[i]=p.try_read(0).result;done.fetch_add(1,std::memory_order_release);
            while(!again.load(std::memory_order_acquire))std::this_thread::yield();
            second[i]=p.try_read(1).result;
        };
        std::thread x(drive,0),y(drive,1);
        while(ready.load(std::memory_order_acquire)!=2)std::this_thread::yield();
        go.store(true,std::memory_order_release);
        while(done.load(std::memory_order_acquire)!=2)std::this_thread::yield();
        assert(a.size()==0&&b.size()==0&&a.try_write(33)&&b.try_write(44));
        again.store(true,std::memory_order_release);x.join();y.join();
        const std::size_t w=first[0].status==Status::Value?0:1,l=1-w;
        assert(first[w].status==Status::Value&&first[w].count==2);
        assert(first[w].values[0]==(w==0?11:22)&&first[w].values[1]==(w==0?22:11));
        assert(first[l].status==Status::Miss&&first[l].count==0);
        assert(second[w].status==Status::Exhausted&&second[l].status==Status::Value&&second[l].count==2);
        assert(second[l].values[0]==(l==0?33:44)&&second[l].values[1]==(l==0?44:33));
        assert(a.size()==0&&b.size()==0);
    }
    // Trusted serialized carrier migration; publication still owns the gate.
    {
        Channel a,b;
        Pair p({&a,&b},2,{0,0,0,0,0},true);
        std::thread first([&]{assert(p.try_read(0).result.status==Status::Miss);});
        first.join();
        assert(a.try_write(1)&&a.try_write(2)&&b.try_write(3)&&b.try_write(4));
        std::atomic<bool> entered{false},release{false},reentered{false};
        auto sub=a.subscribe_writable([&](const auto&){
            try{(void)p.try_read(0);}catch(const std::logic_error&){reentered=true;}
            entered.store(true,std::memory_order_release);
            while(!release.load(std::memory_order_acquire))std::this_thread::yield();
        });
        std::thread worker([&]{assert(p.try_read(0).result.status==Status::Value);});
        while(!entered.load(std::memory_order_acquire))std::this_thread::yield();
        bool denied=false;
        try{(void)p.try_read(0);}catch(const std::logic_error&){denied=true;}
        release.store(true,std::memory_order_release);
        worker.join();assert(denied&&reentered&&sub.close());
        assert(p.try_read(1).result.status==Status::Value);
        bool backward=false;try{(void)p.try_read(0);}catch(const std::invalid_argument&){backward=true;}
        assert(backward&&p.try_read(1).result.status==Status::Miss);
        Pair affine({&a,&b},2,{0,0,0,0,0});
        std::thread foreign([&]{
            bool rejected=false;try{(void)affine.try_read(0);}catch(const std::logic_error&){rejected=true;}
            assert(rejected);
        });foreign.join();
    }
    std::cout<<"NATIVE_COMBINATION_CARRIER_PASS\n";
    std::uint64_t traces=0,edges=0;
    for(std::size_t n=1;n<=3;n++)for(int seq=0;seq<32768;seq++){
        Channel a,b,c;std::array<Channel*,3> cs{&a,&b,&c};
        Probe p(cs,n,{1,2,0,0,2});
        std::array<std::deque<I>,3> q;std::array<bool,3> closed{};
        I now=0,last=-2;int count=0,digits=seq;
        for(int j=0;j<5;j++,digits/=8){
            const int action=digits%8;
            if(action==0)++now;
            else if(action<=3){const auto i=static_cast<std::size_t>(action-1);const I v=j*3+static_cast<I>(i);
                const bool ok=!closed[i]&&q[i].size()<2;assert(cs[i]->try_write(v)==ok);if(ok)q[i].push_back(v);}
            else if(action<=6){const auto i=static_cast<std::size_t>(action-4);assert(cs[i]->close()==!closed[i]);closed[i]=true;}
            else{
                std::array<std::size_t,3> chosen{};std::size_t k=0,possible=0;
                for(std::size_t i=0;i<3;i++){if(!q[i].empty()||!closed[i])++possible;if(!q[i].empty()&&k<n)chosen[k++]=i;}
                const auto o=p.try_read(now);const auto& r=o.result;
                if(count==2)assert(r.status==Status::Exhausted);
                else if(now-last<2)assert(r.status==Status::Miss&&o.next_tick==last+2);
                else if(k<n)assert(r.status==(possible<n?Status::Exhausted:Status::Miss));
                else{assert(r.status==Status::Value&&r.count==n);for(std::size_t m=0;m<n;m++){
                    auto i=chosen[m];assert(r.indices[m]==i&&r.values[m]==q[i].front());q[i].pop_front();}
                    last=now;++count;}
            }
            for(std::size_t i=0;i<3;i++)assert(cs[i]->size()==q[i].size()&&cs[i]->pending_readers()==0);
            ++edges;
        }
        ++traces;
    }
    assert(traces==98304&&edges==491520);
    std::cout<<"NATIVE_COMBINATION_PASS traces="<<traces<<" transitions="<<edges<<" races=128\n";
}
