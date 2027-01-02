// Host-only composition of the existing ready table with a bounded output lane.
// The real pipe is drained by an independent sink; not a compiled Atto guest.
#include "ready_table.hpp"
#include <unistd.h>
#include <cerrno>

class OutputLane {
    struct Pending { Ticket ticket; char byte; };
    ReadyTable<2>& ready;
    std::mutex mutex;
    std::optional<char> record;
    bool active=false, sealed=false, failed=false;
    std::array<Pending,2> pending{};
    size_t count=0;
    void erase(size_t i) { for(size_t j=i+1;j<count;++j)pending[j-1]=pending[j]; --count; }
    void promote() {
        if(!record && count && !sealed && !failed) {
            auto p=pending[0]; erase(0); record=p.byte;
            assert(ready.complete(p.ticket,Outcome::admitted));
        }
    }
public:
    explicit OutputLane(ReadyTable<2>& r):ready(r){}
    enum class Status { admitted, parked, denied };
    struct Submission { Status status; std::optional<Ticket> ticket; };
    Submission submit(Identity id,char byte) {
        std::lock_guard lock(mutex);
        if(sealed||failed)return {Status::denied,{}};
        if(!record && !count) {record=byte;return {Status::admitted,{}};}
        if(count==pending.size())return {Status::denied,{}};
        auto t=ready.reserve(id);if(!t)return {Status::denied,{}};
        if(!ready.arm(*t)){assert(ready.rollback(*t));return {Status::denied,{}};}
        pending[count++]={*t,byte};return {Status::parked,t};
    }
    std::optional<char> take() {
        std::lock_guard lock(mutex);
        if(active||!record||failed)return {};
        active=true;return record;
    }
    // Single trusted sink; no overlapping or stale finish callbacks permitted.
    void finish(bool ok) {
        std::lock_guard lock(mutex);assert(active&&record);
        active=false;record.reset();
        if(!ok){failed=true;while(count){auto p=pending[0];erase(0);assert(ready.complete(p.ticket,Outcome::failed));}}
        else promote();
    }
    bool cancel(Ticket t) {
        std::lock_guard lock(mutex);
        for(size_t i=0;i<count;++i)if(pending[i].ticket==t){erase(i);assert(ready.complete(t,Outcome::cancelled));promote();return true;}
        return false;
    }
    void seal() {
        std::lock_guard lock(mutex);sealed=true;
        while(count){auto p=pending[0];erase(0);assert(ready.complete(p.ticket,Outcome::failed));}
    }
    std::pair<size_t,size_t> accounting() {std::lock_guard lock(mutex);return {record.has_value(),count};}
};
static void transfer(int fd,char byte){ssize_t n;do{n=write(fd,&byte,1);}while(n<0&&errno==EINTR);assert(n==1);}
static char receive(int fd){char b=0;ssize_t n;do{n=read(fd,&b,1);}while(n<0&&errno==EINTR);assert(n==1);return b;}
static void exercise(unsigned round,unsigned mode){
    using S=OutputLane::Status;
    ReadyTable<2> ready(round+1);OutputLane lane(ready);
    int fd[2];assert(pipe(fd)==0);
    assert(lane.submit({1,1,1,1},'A').status==S::admitted);
    auto a=lane.take();assert(a&&*a=='A');
    auto b=lane.submit({1,2,1,1},'B'),c=lane.submit({1,3,1,1},'C');
    assert(b.status==S::parked&&c.status==S::parked);
    assert(lane.submit({1,4,1,1},'D').status==S::denied);
    assert((lane.accounting()==std::pair<size_t,size_t>{1,2}));
    assert(!ready.dispatch()); // scheduler can run unrelated work here
    unsigned unrelated=0;for(unsigned i=0;i<100;++i)++unrelated;assert(unrelated==100);
    if(mode!=1)assert(ready.retire(*b.ticket,20));
    assert(ready.retire(*c.ticket,30));
    std::thread sink([&]{if(mode==2){lane.finish(false);return;}transfer(fd[1],*a);lane.finish(true);});
    sink.join();
    if(mode==1){assert(!ready.dispatch());assert(ready.retire(*b.ticket,20));}
    auto first=ready.wait_dispatch();assert(first&&first->ticket==*b.ticket&&first->frame==20);
    if(mode==2){assert(first->outcome==Outcome::failed);auto second=ready.wait_dispatch();assert(second&&second->ticket==*c.ticket&&second->outcome==Outcome::failed);}
    else {
        assert(first->outcome==Outcome::admitted&&receive(fd[0])=='A');
        assert(!lane.cancel(*b.ticket));
        if(mode==3){assert(lane.cancel(*c.ticket));auto r=ready.wait_dispatch();assert(r&&r->outcome==Outcome::cancelled);}
        auto x=lane.take();assert(x&&*x=='B');transfer(fd[1],*x);lane.finish(true);assert(receive(fd[0])=='B');
        if(mode!=3){auto r=ready.wait_dispatch();assert(r&&r->ticket==*c.ticket&&r->outcome==Outcome::admitted);auto y=lane.take();assert(y&&*y=='C');transfer(fd[1],*y);lane.finish(true);assert(receive(fd[0])=='C');}
    }
    lane.seal();ready.seal();assert(!ready.wait_dispatch());
    assert((ready.accounting()==std::pair<size_t,size_t>{0,0}));assert((lane.accounting()==std::pair<size_t,size_t>{0,0}));
    assert(close(fd[0])==0&&close(fd[1])==0);
}
int main(){for(unsigned i=0;i<4000;++i)exercise(i,i%4);std::cout<<"COMPOSED_PASS rounds=4000 dispatches=8000 modes=4\n";}
