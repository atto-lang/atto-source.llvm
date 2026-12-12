// Linux host reference, not a compiled Atto guest or production reactor.
#include "output_lane.hpp"
#include <fcntl.h>
#include <poll.h>
#include <csignal>
#include <algorithm>
static ssize_t write_retry(int fd,const void* p,size_t n){ssize_t r;do{r=write(fd,p,n);}while(r<0&&errno==EINTR);return r;}
static size_t saturate(int fd){
    std::array<char,4096> data{};data.fill('x');size_t total=0;
    for(;;){auto n=write_retry(fd,data.data(),data.size());if(n<0){assert(errno==EAGAIN);break;}assert(n>0);total+=size_t(n);assert(total<=1048576);}
    for(;;){auto n=write_retry(fd,data.data(),1);if(n<0){assert(errno==EAGAIN);break;}assert(n==1);++total;assert(total<=1048576);}
    assert(total>0);return total;
}
static void drain(int fd,size_t remaining,char expected){
    std::array<char,4096> data{};
    while(remaining){ssize_t n;do{n=read(fd,data.data(),std::min(remaining,data.size()));}while(n<0&&errno==EINTR);
        assert(n>0);for(ssize_t i=0;i<n;++i)assert(data[size_t(i)]==expected);remaining-=size_t(n);}
}
static void exercise(unsigned round,bool broken){
    using S=OutputLane::Status;
    ReadyTable<2> ready(round+1);OutputLane lane(ready);
    int fd[2];assert(pipe(fd)==0);auto flags=fcntl(fd[1],F_GETFL);assert(flags>=0);assert(fcntl(fd[1],F_SETFL,flags|O_NONBLOCK)==0);
    auto fill=saturate(fd[1]);
    assert(lane.submit({1,1,1,1},'A').status==S::admitted);auto a=lane.take();assert(a&&*a=='A');
    auto b=lane.submit({1,2,1,1},'B');assert(b.status==S::parked);assert(ready.retire(*b.ticket,20));
    std::barrier attempted(2);
    std::thread sink([&]{assert(write_retry(fd[1],&*a,1)==-1&&errno==EAGAIN);attempted.arrive_and_wait();
        pollfd p{fd[1],POLLOUT,0};int r;do{r=poll(&p,1,5000);}while(r<0&&errno==EINTR);assert(r==1);
        if(broken){assert(p.revents&POLLERR);assert(write_retry(fd[1],&*a,1)==-1&&errno==EPIPE);lane.finish(false);}
        else{assert(p.revents&POLLOUT);assert(write_retry(fd[1],&*a,1)==1);lane.finish(true);}
    });
    attempted.arrive_and_wait();assert(!ready.dispatch());assert((lane.accounting()==std::pair<size_t,size_t>{1,1}));
    // Actual dispatch of a second independent reference continuation while the pipe is full.
    auto u=ready.reserve({1,3,1,1});assert(u&&ready.arm(*u));assert(ready.complete(*u,Outcome::admitted));assert(ready.retire(*u,30));
    auto independent=ready.wait_dispatch();assert(independent&&independent->ticket==*u&&independent->frame==30);assert(!ready.dispatch());
    if(broken){assert(close(fd[0])==0);fd[0]=-1;}else drain(fd[0],fill,'x');
    auto result=ready.wait_dispatch();assert(result&&result->ticket==*b.ticket&&result->frame==20);
    sink.join();
    if(broken){assert(result->outcome==Outcome::failed);assert(!lane.take());}
    else{assert(result->outcome==Outcome::admitted);drain(fd[0],1,'A');auto x=lane.take();assert(x&&*x=='B');assert(write_retry(fd[1],&*x,1)==1);lane.finish(true);drain(fd[0],1,'B');}
    lane.seal();ready.seal();assert(!ready.wait_dispatch());assert((ready.accounting()==std::pair<size_t,size_t>{0,0}));assert((lane.accounting()==std::pair<size_t,size_t>{0,0}));
    if(fd[0]>=0){assert(close(fd[0])==0);}assert(close(fd[1])==0);
}
int main(){assert(std::signal(SIGPIPE,SIG_IGN)!=SIG_ERR);for(unsigned i=0;i<1000;++i)exercise(i,i%2==1);std::cout<<"PIPE_PASS rounds=1000 EAGAIN=1000 POLLOUT=500 EPIPE=500 independent_dispatch=1000 writer_dispatch=1000\n";}
