#include "CbcAsyncReservationV1.hpp"
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <poll.h>
#include <sys/eventfd.h>
#include <thread>
#include <unistd.h>
using L=atto_multi_pool_v1::Ledger<2,4>;
using R=atto_cbc_v1::AsyncReservation<2,4,2>;
using C=R::Completion;
using W=R::DrainWait;
static void need(bool ok){if(!ok)std::abort();}
int main(){
    unsigned cases=0, data=0, cancelled=0, eof=0, timed=0, releases=0;
    for(unsigned rep=0;rep<8;++rep)for(unsigned mode=0;mode<4;++mode){
        L l({65,4}); R r(l);
        // Charge the buffer and all three descriptors before acquiring them.
        auto a=r.admit({64,3},3), peer=r.admit({1,1},1);
        need(a&&peer&&l.used()==L::Counts{65,4});
        need(r.wait_until_drained(R::Clock::now())==W::not_closed);
        int fd[2]; need(pipe(fd)==0);
        int wake=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);need(wake>=0);
        auto buffer=static_cast<char*>(std::malloc(64));need(buffer!=nullptr);
        std::latch idle(1), start(1), ready(1), release(1), waiter_started(1);
        std::thread worker([&]{
            pollfd fds[2]={{fd[0],POLLIN,0},{wake,POLLIN,0}};
            need(poll(fds,2,1)==0); // real kernel wait with neither fd ready
            idle.count_down();start.wait();
            need(poll(fds,2,5000)>0);
            if(fds[1].revents&POLLIN){need(mode==1||mode==2);++cancelled;}
            else if(fds[0].revents&POLLIN){need(mode==0&&read(fd[0],buffer,64)==1&&buffer[0]=='x');++data;}
            else {need(mode==3&&(fds[0].revents&POLLHUP)&&read(fd[0],buffer,64)==0);++eof;}
            ready.count_down();release.wait();
            std::free(buffer);need(close(fd[0])==0);
            need(r.confirm_relinquished(*a,1)==C::pending);
        });
        idle.wait();++timed;
        need(r.close_admission());
        if(mode==1||mode==2){need(r.request_cancel(*a));need(eventfd_write(wake,1)==0);}
        if(mode==0||mode==2)need(write(fd[1],"x",1)==1);
        if(mode==3)need(close(fd[1])==0);
        start.count_down();ready.wait();
        need(r.wait_until_drained(R::Clock::now())==W::deadline_expired);
        need(l.used()==L::Counts{65,4});
        need(r.confirm_relinquished(*peer,1)==C::retired);
        need(l.used()==L::Counts{64,3});
        W observed=W::not_closed;
        std::thread waiter([&]{waiter_started.count_down();observed=r.wait_until_drained(R::Clock::now()+std::chrono::seconds(5));});
        waiter_started.wait();release.count_down();worker.join();
        // Worker released its buffer and read fd, but the controller still owns
        // the wake fd (and, except EOF, the write fd). No partial refund.
        need(l.used()==L::Counts{64,3});
        need(r.wait_until_drained(R::Clock::now())==W::deadline_expired);
        if(mode!=3)need(close(fd[1])==0);
        need(close(wake)==0);
        need(r.confirm_relinquished(*a,2)==C::retired);
        waiter.join();need(observed==W::drained);
        need(r.wait_until_drained(R::Clock::now())==W::drained);
        need(r.confirm_relinquished(*a,2)==C::rejected);
        need(l.used()==L::Counts{});++cases;releases+=4;
    }
    std::printf("CBC_REACTOR_RESERVATION_PASS cases=%u data=%u cancelled=%u eof=%u idle_timeouts=%u releases=%u\n",cases,data,cancelled,eof,timed,releases);
}
