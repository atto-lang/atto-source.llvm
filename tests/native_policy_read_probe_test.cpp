#include "oreslang/runtime/NativePolicyReadProbe.hpp"
#include <atomic>
#include <cassert>
#include <thread>
#include <deque>
#include <iostream>
#include <limits>

using Channel = oreslang::runtime::NativeSelectableI64Channel<2>;
using Probe = oreslang::runtime::NativePolicyReadProbe<2, 4, 2>;
using One = oreslang::runtime::NativePolicyReadProbe<1, 4, 2>;
using I = std::int64_t;
using oreslang::ReadyPolicyConfig;

int main() {
    {
        Channel a,b;
        const ReadyPolicyConfig cfg{1,10,0,0,2};
        Probe p({{{&a,cfg},{&b,cfg}}});
        assert(a.try_write(1)&&a.try_write(2)&&b.try_write(3));
        assert(p.try_read(0).value==1);
        assert(p.try_read(0).value==3);
        const auto miss=p.try_read(9);
        assert(miss.kind==Probe::Kind::miss&&miss.next_tick==10);
        assert(a.size()==1&&a.pending_readers()==0);
        assert(p.try_read(10).value==2);
        assert(a.pending_readers()==0&&b.pending_readers()==0);
    }
    {
        Channel a;
        const ReadyPolicyConfig cfg{1,2,0,0,0};
        One p({{{&a,cfg}}});
        assert(a.try_write(1)&&a.try_write(2));
        bool reentry_rejected=false;
        const auto sub=a.subscribe_writable([&](const auto&){
            try { (void)p.try_read(0); } catch(const std::logic_error&) { reentry_rejected=true; }
        });
        assert(p.try_read(0).value==1&&reentry_rejected);
        assert(sub.close());
        assert(p.try_read(0).kind==One::Kind::miss&&a.size()==1);
        assert(p.try_read(2).value==2);
        assert(a.close());
        assert(p.try_read(4).kind==One::Kind::eof);
        assert(p.try_read(4).kind==One::Kind::exhausted);
    }
    {
        Channel a;
        const ReadyPolicyConfig cfg{1,2,0,0,0};
        bool alias=false;
        try { Probe p({{{&a,cfg},{&a,cfg}}}); }
        catch(const std::invalid_argument&) { alias=true; }
        assert(alias);
        One p({{{&a,cfg}}});
        const I m=std::numeric_limits<I>::max();
        assert(a.try_write(1)&&a.try_write(2)&&p.try_read(m-1).value==1);
        bool overflow=false,backward=false;
        try { (void)p.try_read(m); } catch(const std::invalid_argument&) { overflow=true; }
        try { (void)p.try_read(0); } catch(const std::invalid_argument&) { backward=true; }
        assert(overflow&&backward&&a.size()==1);
    }
    // Each thread owns its own activation, but both contend on one real channel.
    // A losing probe must preserve its one-shot credit for the next message.
    for (int race=0; race<128; ++race) {
        Channel a;
        assert(a.try_write(41));
        std::atomic<int> ready{0}, finished{0};
        std::atomic<bool> start{false}, again{false};
        std::array<One::Outcome,2> first{}, second{};
        auto drive=[&](std::size_t i){
            const ReadyPolicyConfig cfg{0,0,0,0,1};
            One p({{{&a,cfg}}});
            ready.fetch_add(1,std::memory_order_release);
            while(!start.load(std::memory_order_acquire)) std::this_thread::yield();
            first[i]=p.try_read(0);
            finished.fetch_add(1,std::memory_order_release);
            while(!again.load(std::memory_order_acquire)) std::this_thread::yield();
            second[i]=p.try_read(1);
        };
        std::thread x(drive,0), y(drive,1);
        while(ready.load(std::memory_order_acquire)!=2) std::this_thread::yield();
        start.store(true,std::memory_order_release);
        while(finished.load(std::memory_order_acquire)!=2) std::this_thread::yield();
        assert(a.size()==0&&a.try_write(42));
        again.store(true,std::memory_order_release);
        x.join();y.join();
        std::size_t winner=first[0].kind==One::Kind::value?0:1, loser=1-winner;
        assert(first[winner].kind==One::Kind::value&&first[winner].value==41);
        assert(first[loser].kind==One::Kind::miss);
        assert(second[winner].kind==One::Kind::exhausted);
        assert(second[loser].kind==One::Kind::value&&second[loser].value==42);
        assert(a.size()==0&&a.pending_readers()==0);
    }
    std::uint64_t edges=0;
    for(int seq=0;seq<7776;seq++){
        Channel a,b;
        const ReadyPolicyConfig cfg{1,2,0,0,2};
        Probe p({{{&a,cfg},{&b,cfg}}});
        std::array<Channel*,2> ch{&a,&b};
        std::array<std::deque<I>,2> q;
        std::array<I,2> last{-2,-2};
        std::array<int,2> count{};
        std::size_t cursor=0;
        I now=0;
        int digits=seq;
        for(int j=0;j<5;j++,digits/=6){
            const int action=digits%6;
            if(action==0)++now;
            else if(action==1||action==2){
                const std::size_t i=static_cast<std::size_t>(action-1);
                const I v=10*j+static_cast<I>(i);
                const bool ok=q[i].size()<2;
                assert(ch[i]->try_write(v)==ok);
                if(ok)q[i].push_back(v);
            }else{
                std::size_t winner=2;
                for(std::size_t k=0;k<2;k++){
                    const auto i=(cursor+k)%2;
                    if(count[i]<2&&now-last[i]>=2&&!q[i].empty()){winner=i;break;}
                }
                const auto r=p.try_read(now);
                if(winner==2)assert(r.kind==(count[0]==2&&count[1]==2?Probe::Kind::exhausted:Probe::Kind::miss));
                else{
                    assert(r.kind==Probe::Kind::value&&r.index==winner&&r.value==q[winner].front());
                    q[winner].pop_front();last[winner]=now;++count[winner];cursor=(winner+1)%2;
                }
            }
            for(std::size_t i=0;i<2;i++)assert(ch[i]->size()==q[i].size()&&ch[i]->pending_readers()==0);
            ++edges;
        }
    }
    assert(edges==38880);
    std::cout<<"NATIVE_POLICY_READ_PROBE_PASS traces=7776 races=128 transitions="<<edges<<'\n';
}
