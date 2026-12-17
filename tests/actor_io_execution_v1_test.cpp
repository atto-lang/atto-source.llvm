#include "ActorIoExecutionV1.hpp"
#include <atomic>
#include <future>
#include <iostream>
#include <poll.h>
#include <unistd.h>
using namespace atto::host;
void check(bool b){if(!b)throw std::logic_error("worker fence invariant");}
struct Pipe {
    int fd[2];
    Pipe(){if(::pipe(fd)!=0)throw std::runtime_error("pipe");}
    ~Pipe(){::close(fd[0]);::close(fd[1]);}
};
int main(){
    for(unsigned i=0;i<128;++i){
        Pipe pipe;ActorRetirementLedgerV1 ledger(2);auto handler=ledger.begin_handler();
        ActorIoExecutionV1 work(ledger,handler,std::vector<std::uint8_t>(16,0));
        std::promise<void> entered;auto ready=entered.get_future();
        auto worker=std::async(std::launch::async,[&]{return work.run([&](auto& buffer){
            entered.set_value();struct pollfd p{pipe.fd[0],POLLIN,0};
            check(::poll(&p,1,5000)==1);check(::read(pipe.fd[0],buffer.data(),1)==1);
        });});
        ready.get();ledger.close();ledger.finish_handler(handler);
        check(work.request_cancel());check(!work.request_cancel());
        check(ledger.stats().io==1&&!ledger.try_retire());
        check(worker.wait_for(std::chrono::milliseconds(0))!=std::future_status::ready);
        const std::uint8_t byte=static_cast<std::uint8_t>(i);check(::write(pipe.fd[1],&byte,1)==1);
        auto result=worker.get();check(!result.error&&result.buffer.size()==16&&result.buffer[0]==byte);
        check(ledger.stats().callbacks==1&&!ledger.try_retire());
        bool denied=false;try{work.run([](auto&){});}catch(const std::logic_error&){denied=true;}check(denied);
        ledger.start_callback(result.ticket);check(!ledger.try_retire());ledger.finish_handler(result.ticket);check(ledger.try_retire());
    }
    // Error return after the operation has stopped, and failed submission/no-op.
    for(unsigned i=0;i<128;++i){
        ActorRetirementLedgerV1 l(2);auto h=l.begin_handler();ActorIoExecutionV1 w(l,h,{1,2,3});
        l.close();l.finish_handler(h);auto done=w.run([&](auto& b){if(i%2){b[0]=9;throw std::runtime_error("worker failed");}});
        check(static_cast<bool>(done.error)==static_cast<bool>(i%2));check(done.buffer[0]==(i%2?9:1));
        check(!l.try_retire());l.start_callback(done.ticket);l.finish_handler(done.ticket);check(l.try_retire());
    }
    std::cout<<"IO_EXECUTION_PASS|pipe_reads=128|error_or_noop=128\n";
}
