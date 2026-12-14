// Host-only Linux regression using the existing epoll and lifecycle APIs.
// The trace domain and one-byte charges are test-owned, not runtime quotas.
#include "oreslang/runtime/AsyncIoEpollOperation.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
using namespace oreslang::runtime;
static void need(bool ok) { if (!ok) throw std::runtime_error("epoll trace check failed"); }
struct Trace {
    unsigned seq=0;
    void start() { std::cout << "{\"schema\":\"reactor-credit-v2\",\"itemLimit\":\"2\",\"byteLimit\":\"2\",\"events\":["; }
    void event(const char* action, const char* slot, AsyncIoTicket t, bool quiet=false) {
        if (seq) std::cout << ',';
        std::cout << "{\"seq\":" << seq++ << ",\"action\":\"" << action
                  << "\",\"slot\":\"" << slot << "\",\"generation\":\"" << t.generation
                  << "\",\"ticket\":\"" << t.operation_id << "\",\"bytes\":\"1\"";
        if (quiet) std::cout << ",\"quiet\":true";
        std::cout << '}';
    }
    void close() { std::cout << ",{\"seq\":" << seq++ << ",\"action\":\"close\"}"; }
    void end() { std::cout << "]}\n"; }
};
static void make_ready(int fd) {
    const char c='p'; const auto r=try_write(fd,&c,1);
    need(r.disposition==IoDisposition::transferred && r.size==1);
}
static void read_ready(int fd) {
    char c{}; const auto r=try_read(fd,&c,1);
    need(r.disposition==IoDisposition::transferred && r.size==1 && c=='p');
}
static void settle(Trace& trace,const char* slot,AsyncIoTicket ticket,
                   AsyncIoOperationLifecycle& life,AsyncIoEpollOperation& op) {
    need(!op.armed() && !life.registered() && !life.callback_inflight());
    need(op.retire() && life.ready_to_reclaim() && !op.retire());
    trace.event("settle",slot,ticket,true);
}
int main() {
    try {
        int a[2], b[2];
        need(::socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0,a)==0);
        OwnedSocketFd ar(a[0]),aw(a[1]);
        need(::socketpair(AF_UNIX,SOCK_STREAM|SOCK_NONBLOCK|SOCK_CLOEXEC,0,b)==0);
        OwnedSocketFd br(b[0]),bw(b[1]);
        EpollReadiness reactor;
        std::array<EpollReadiness::Ready,EpollReadiness::max_batch> ready{};
        Trace trace; trace.start();
        const AsyncIoTicket old_t{31,1,1};
        AsyncIoOperationLifecycle old_life(old_t);
        AsyncIoEpollOperation old(reactor,old_life,old_t,ar.get(),EPOLLIN,1);
        old.arm(); trace.event("admit","a",old_t);
        for (std::uint64_t i=1;i<=64;++i) {
            const AsyncIoTicket t{32,i,i+1};
            AsyncIoOperationLifecycle life(t);
            AsyncIoEpollOperation op(reactor,life,t,br.get(),EPOLLIN,i+1);
            op.arm(); trace.event("admit","b",t);
            make_ready(bw.get());
            need(reactor.wait(ready,1000)==1 && ready[0].token==i+1);
            need(op.claim_ready(ready[0])); read_ready(br.get());
            need(op.finish_callback(AsyncIoTerminal::success));
            trace.event("complete","b",t);
            need(!op.retire()); op.disarm(); settle(trace,"b",t,life,op);
            need(old_life.terminal()==AsyncIoTerminal::pending && old.armed());
        }
        make_ready(aw.get());
        need(reactor.wait(ready,1000)==1 && old.claim_ready(ready[0]));
        const auto old_ready=ready[0];
        need(old.cancel()); trace.event("cancel","a",old_t);
        need(old_life.callback_inflight() && !old.retire() && !old_life.ready_to_reclaim());
        read_ready(ar.get());
        need(!old.finish_callback(AsyncIoTerminal::success));
        need(old_life.terminal()==AsyncIoTerminal::cancelled);
        settle(trace,"a",old_t,old_life,old);
        const AsyncIoTicket fresh_t{31,2,66};
        AsyncIoOperationLifecycle fresh_life(fresh_t);
        AsyncIoEpollOperation fresh(reactor,fresh_life,fresh_t,ar.get(),EPOLLIN,66);
        fresh.arm(); trace.event("admit","a",fresh_t);
        need(!fresh.claim_ready(old_ready) && !old.claim_ready(old_ready));
        make_ready(aw.get());
        need(reactor.wait(ready,1000)==1 && fresh.claim_ready(ready[0]));
        read_ready(ar.get()); need(fresh.finish_callback(AsyncIoTerminal::success));
        trace.event("complete","a",fresh_t); trace.close();
        fresh.disarm(); settle(trace,"a",fresh_t,fresh_life,fresh);
        need(reactor.wait(ready,0)==0); trace.end();
    } catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
