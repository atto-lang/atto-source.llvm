#include "ActorIoExecutionV1.hpp"
#include <chrono>
#include <future>
#include <iostream>
#include <poll.h>
#include <unistd.h>
using namespace atto::host;
using namespace std::chrono_literals;
static void check(bool ok){if(!ok)throw std::logic_error("two-worker settlement invariant");}
template<class F> static void denied(F f){bool caught=false;try{f();}catch(const std::logic_error&){caught=true;}check(caught);}
struct Pipe {
    int fd[2];
    Pipe(){if(::pipe(fd)!=0)throw std::runtime_error("pipe");}
    ~Pipe(){::close(fd[0]);::close(fd[1]);}
    void send(std::uint8_t v){check(::write(fd[1],&v,1)==1);}
};
int main(){
    unsigned cases=0;
    for(unsigned mode=0;mode<8;++mode)for(unsigned round=0;round<16;++round){
        ActorRetirementLedgerV1 l(3,24),peer(2,8);
        auto h=l.begin_handler(),ph=peer.begin_handler();
        ActorIoExecutionV1 a(l,h,ActorIoExecutionV1::AllocateBuffer{},8),b(l,h,ActorIoExecutionV1::AllocateBuffer{},16);
        auto pt=peer.launch_io(ph,8);
        Pipe pipes[2];
        std::promise<void> entered[2];
        auto e0=entered[0].get_future(),e1=entered[1].get_future();
        auto run=[&](ActorIoExecutionV1& w,unsigned i){return w.run([&](auto& buf){
            entered[i].set_value();struct pollfd p{pipes[i].fd[0],POLLIN,0};
            check(::poll(&p,1,5000)==1);check(::read(pipes[i].fd[0],buf.data(),1)==1);
            if(mode&(1u<<i))throw std::runtime_error("injected operation failure");
        });};
        auto x=std::async(std::launch::async,[&]{return run(a,0);});
        auto y=std::async(std::launch::async,[&]{return run(b,1);});
        check(e0.wait_for(5s)==std::future_status::ready&&e1.wait_for(5s)==std::future_status::ready);
        l.close();l.finish_handler(h);peer.close();peer.finish_handler(ph);
        check(a.request_cancel()&&b.request_cancel());check(!a.request_cancel()&&!b.request_cancel());
        check(l.stats().io==2&&l.io_budget().used==24&&!l.try_retire());
        denied([&]{l.complete_io(pt);});
        const unsigned first=(mode>>2)&1u,second=1-first;
        auto& f=first?y:x;auto& s=first?x:y;
        pipes[first].send(static_cast<std::uint8_t>(41+first));
        auto c=f.get();check(c.buffer.size()==(first?16u:8u)&&c.buffer[0]==41+first);
        check(bool(c.error)==bool(mode&(1u<<first)));
        check(s.wait_for(0ms)!=std::future_status::ready);
        check(l.stats().io==1&&l.stats().callbacks==1&&l.io_budget().used==24&&!l.try_retire());
        denied([&]{peer.start_callback(c.ticket);});
        l.start_callback(c.ticket);check(l.stats().handlers==1&&!l.try_retire());
        l.finish_handler(c.ticket);denied([&]{l.finish_handler(c.ticket);});
        check(l.stats().io==1&&l.io_budget().used==(second?16u:8u)&&!l.try_retire());
        check(peer.io_budget().used==8&&peer.stats().io==1&&!peer.try_retire());
        pipes[second].send(static_cast<std::uint8_t>(41+second));
        auto d=s.get();check(d.buffer.size()==(second?16u:8u)&&d.buffer[0]==41+second);
        check(bool(d.error)==bool(mode&(1u<<second)));
        check(l.stats().callbacks==1&&!l.try_retire());
        l.start_callback(d.ticket);check(!l.try_retire());l.finish_handler(d.ticket);
        check(l.io_budget().used==0&&l.try_retire()&&l.stats().retired);
        check(!peer.try_retire());peer.complete_io(pt);peer.start_callback(pt);peer.finish_handler(pt);check(peer.try_retire());
        ++cases;
    }
    check(cases==128);
    std::cout<<"TWO_WORKER_SETTLEMENT_PASS cases=128 pipe_reads=256 guest=no\n";
}
