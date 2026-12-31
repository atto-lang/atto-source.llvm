#include "CbcAsyncReservationV1.hpp"
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <latch>
#include <thread>
#include <unistd.h>
using L=atto_multi_pool_v1::Ledger<2,4>;
using R=atto_cbc_v1::AsyncReservation<2,4,2>;
using C=R::Completion;
static void need(bool ok){if(!ok)std::abort();}
int main(){
    unsigned cases=0, reads=0, duplicate=0;
    for(unsigned i=0;i<32;++i){
        L l({8,3}), other({8,3}); R r(l), foreign(other);
        auto foreign_owner=foreign.admit({6,2},3); need(foreign_owner.has_value());
        auto a=r.admit({6,2},3), peer=r.admit({2,1},1);
        need(a&&peer&&l.used()==L::Counts{8,3});
        need(!r.admit({0,0},1));
        need(foreign.confirm_relinquished(*a,1)==C::rejected);
        need(!foreign.request_cancel(*a)&&other.used()==L::Counts{6,2});
        need(foreign.confirm_relinquished(*foreign_owner,1)==C::pending);
        need(foreign.confirm_relinquished(*foreign_owner,2)==C::retired&&other.used()==L::Counts{});
        need(r.confirm_relinquished(*a,0)==C::rejected);
        need(r.confirm_relinquished(*a,3)==C::rejected);
        int fd[2]; need(pipe(fd)==0);
        std::latch started(1), proceed(1);
        std::thread worker([&]{
            started.count_down(); proceed.wait();
            char ch=0; need(read(fd[0],&ch,1)==1&&ch=='x');
            need(close(fd[0])==0);
            need(r.confirm_relinquished(*a,1)==C::retired);
        });
        started.wait();
        need(r.request_cancel(*a)&&!r.request_cancel(*a));
        need(r.confirm_relinquished(*a,2)==C::pending);
        need(r.confirm_relinquished(*a,2)==C::rejected);
        need(l.used()==L::Counts{8,3});
        need(r.confirm_relinquished(*peer,1)==C::retired);
        need(l.used()==L::Counts{6,2});
        need(!r.admit({1,2},1));
        auto next=r.admit({2,1},1); need(next.has_value());
        need(r.confirm_relinquished(*peer,1)==C::rejected);
        need(!r.request_cancel(*peer));
        need(r.close_admission()&&!r.close_admission());
        need(!r.admit({0,0},1)&&r.status().active==2);
        need(l.used()==L::Counts{8,3});
        need(write(fd[1],"x",1)==1&&close(fd[1])==0);
        proceed.count_down(); worker.join(); ++reads;
        need(l.used()==L::Counts{2,1});
        std::atomic<unsigned> won{0}, lost{0};
        auto complete=[&]{auto s=r.confirm_relinquished(*next,1);if(s==C::retired)++won;else if(s==C::rejected)++lost;};
        std::thread t1(complete),t2(complete);t1.join();t2.join();
        need(won==1&&lost==1); ++duplicate;
        need(l.used()==L::Counts{}&&r.status().closed&&r.status().active==0);
        ++cases;
    }
    std::printf("CBC_ASYNC_RESERVATION_PASS cases=%u reads=%u duplicate_races=%u\n",cases,reads,duplicate);
}
