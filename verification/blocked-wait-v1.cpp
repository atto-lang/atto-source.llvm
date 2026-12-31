#include "CbcAsyncReservationV1.hpp"
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <latch>
#include <poll.h>
#include <string>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
using L=atto_multi_pool_v1::Ledger<2,4>;
using R=atto_cbc_v1::AsyncReservation<2,4,2>;
using C=R::Completion;
using W=R::DrainWait;
static void need(bool ok){if(!ok)std::abort();}
// aarch64 Linux has no poll syscall; ppoll is its equivalent there.
#ifdef SYS_poll
static constexpr long POLL_NR=SYS_poll;
static long blocking_poll(pollfd& p,int ms){return syscall(SYS_poll,&p,1,ms);}
#else
static constexpr long POLL_NR=SYS_ppoll;
static long blocking_poll(pollfd& p,int ms){
    timespec t{ms/1000,(ms%1000)*1000000L};
    return syscall(SYS_ppoll,&p,1,&t,nullptr,0);
}
#endif
// Linux-only observation: require positive evidence that the worker entered
// the blocking poll syscall, not merely that it reached a userspace latch.
static bool in_poll(long tid){
    std::ifstream in("/proc/self/task/"+std::to_string(tid)+"/syscall");
    long nr=-1; return bool(in>>nr)&&nr==POLL_NR;
}
int main(){
    unsigned cases=0, observed=0, released=0;
    for(unsigned rep=0;rep<32;++rep){
        L ledger({64,2}); R old(ledger), replacement(ledger);
        auto h=old.admit({64,2},3);need(h.has_value());
        int fd[2];need(pipe(fd)==0);
        auto buffer=static_cast<char*>(std::malloc(64));need(buffer!=nullptr);
        long tid=0; std::latch ready(1),settled(1),release(1);
        std::thread worker([&]{
            tid=syscall(SYS_gettid);ready.count_down();
            pollfd p{fd[0],POLLIN,0};
            need(blocking_poll(p,10000)==1&&(p.revents&POLLIN));
            need(read(fd[0],buffer,64)==1&&buffer[0]=='c');
            settled.count_down();release.wait();
            std::free(buffer);need(close(fd[0])==0);
            need(old.confirm_relinquished(*h,1)==C::pending);
        });
        ready.wait();
        auto limit=R::Clock::now()+std::chrono::seconds(3);
        while(!in_poll(tid)&&R::Clock::now()<limit)std::this_thread::yield();
        need(in_poll(tid));++observed;
        need(old.close_admission()&&old.request_cancel(*h));
        need(old.wait_until_drained(R::Clock::now())==W::deadline_expired);
        need(!replacement.admit({1,0},1)&&!replacement.admit({0,1},1));
        need(write(fd[1],"c",1)==1);settled.wait();
        need(ledger.used()==L::Counts{64,2});
        release.count_down();worker.join();
        need(ledger.used()==L::Counts{64,2});
        need(old.wait_until_drained(R::Clock::now())==W::deadline_expired);
        need(close(fd[1])==0);
        need(old.confirm_relinquished(*h,2)==C::retired);
        need(old.wait_until_drained(R::Clock::now())==W::drained);
        auto next=replacement.admit({64,2},1);need(next.has_value());
        need(replacement.confirm_relinquished(*h,1)==C::rejected);
        need(!replacement.request_cancel(*h));
        need(ledger.used()==L::Counts{64,2});
        // Replacement is a synthetic reservation; no backing was acquired.
        need(replacement.confirm_relinquished(*next,1)==C::retired);
        need(ledger.used()==L::Counts{});++cases;released+=3;
    }
    std::printf("CBC_BLOCKED_WAIT_PASS cases=%u observed_syscalls=%u releases=%u\n",cases,observed,released);
}
