#include "OwnerCompletionPump.hpp"
#include <cstdlib>
#include <future>
#include <iostream>
#include <memory>
#include <thread>
using namespace oreslang::runtime;
using namespace std::chrono_literals;
using P=OwnerCompletionPump<2,1>;
static void check(bool ok){if(!ok)std::abort();}
static std::size_t rank(P& p){
    auto s=p.resource_snapshot();
    check(s.sealed&&s.running<=1&&s.capacity==s.free+s.reserved+s.ready+s.running+s.retired);
    auto r=3*s.reserved+2*s.ready+s.running;
    check(s.drained==(r==0));return r;
}
struct Fault{};
int main(){
    unsigned cases=0,overestimates=0,active_samples=0;
    for(unsigned mode=0;mode<8;++mode)for(unsigned round=0;round<32;++round){
        P a;
        std::promise<std::shared_ptr<P>> made;
        std::promise<void> start,entered,release;
        auto go=start.get_future(),in=entered.get_future(),out=release.get_future();
        auto made_future=made.get_future();
        std::thread worker([&]{
            auto b=std::make_shared<P>();
            made.set_value(b);go.get();
            try{
                auto result=b->run_one(0ms,[&](auto v){
                    check(v==7&&rank(*b)==1);
                    entered.set_value();out.get();
                    check(rank(*b)==1);
                    if(mode&2)throw Fault{};
                });
                check(!(mode&2)&&result==P::Result::ran);
            }catch(const Fault&){check(mode&2);}
            check(rank(*b)==0);
        });
        auto b=made_future.get();
        auto x=a.reserve(),xc=a.reserve(),y=b->reserve(),yc=b->reserve();
        check(x&&xc&&y&&yc);
        a.seal();b->seal();
        auto old=rank(a)+rank(*b);check(old==12);
        check(a.cancel(*xc)&&b->cancel(*yc)&&a.complete(*x,42)&&b->complete(*y,7));
        // Scan straddles real owner-thread claims. Sample one lane before
        // claims, the other while running. No aggregate lock is held.
        auto first=(mode&4)?rank(*b):rank(a);check(first==2);
        start.set_value();in.get();
        std::size_t sampled=0;
        try{
            auto result=a.run_one(0ms,[&](auto v){
                check(v==42&&rank(a)==1&&rank(*b)==1);
                auto second=(mode&4)?rank(a):rank(*b);
                check(second==1);++active_samples;
                sampled=first+second;
                check(sampled==3&&sampled<=old&&rank(a)+rank(*b)==2);
                check(!a.reserve()&&!b->reserve()&&!a.cancel(*x)&&!b->cancel(*y));
                release.set_value();
                if(mode&1)throw Fault{};
            });
            check(!(mode&1)&&result==P::Result::ran);
        }catch(const Fault&){check(mode&1);}
        worker.join();
        auto final=rank(a)+rank(*b);
        check(final==0&&final<sampled&&a.sealed_and_drained()&&b->sealed_and_drained());
        check(a.resource_snapshot().retired==2&&b->resource_snapshot().retired==2);
        check(!a.complete(*x,99)&&!b->complete(*y,99));
        ++cases;++overestimates;
    }
    check(cases==256&&overestimates==256&&active_samples==256);
    std::cout<<"SEALED_SCAN_PASS cases="<<cases<<" conservative="<<overestimates<<" active="<<active_samples<<" guest=no\n";
}
