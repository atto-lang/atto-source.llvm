// Tests for the shared reference table. Not a guest runtime.
#include "ready_table.hpp"

static void boundaries() {
    ReadyTable<2,2> q(1), foreign(2);
    auto a=*q.reserve({1,1,1,1}); auto b=*q.reserve({1,2,1,1});
    auto f=*foreign.reserve(a.identity);
    assert(q.arm(a)); assert(q.arm(b)); assert(foreign.arm(f));
    assert(!foreign.complete(a,Outcome::admitted)); assert(!q.retire(f,0));
    assert(!q.complete(a,static_cast<Outcome>(99)));
    assert(foreign.complete(f,Outcome::cancelled)); assert(foreign.retire(f,0));
    assert(foreign.dispatch()->ticket==f);
    assert(!q.reserve({1,3,1,1})); assert(!q.reserve(a.identity));
    assert(q.complete(a,Outcome::admitted)); assert(!q.dispatch());
    assert(q.retire(b,22)); assert(!q.dispatch());
    assert(q.complete(b,Outcome::cancelled)); assert(q.retire(a,11));
    assert((q.accounting()==std::pair<size_t,size_t>{2,2}));
    assert(q.dispatch()->ticket==b); assert(q.dispatch()->ticket==a); assert(!q.dispatch());
    auto c=*q.reserve(a.identity); assert(c.serial!=a.serial); assert(q.arm(c));
    assert(!q.complete(a,Outcome::failed)); assert(!q.retire(a,0));
    assert(q.retire(c,33)); assert(q.complete(c,Outcome::failed));
    assert(q.dispatch()->frame==33); auto d=*q.reserve(b.identity); assert(q.arm(d));
    q.seal(); assert(!q.reserve({1,4,1,1}));
    assert(q.complete(d,Outcome::admitted)); assert(q.retire(d,44));
    assert(q.dispatch()->outcome==Outcome::admitted);
    assert((q.accounting()==std::pair<size_t,size_t>{0,0}));
    ReadyTable<1,1> exhausted(3); auto t=*exhausted.reserve({1,1,1,1}); assert(exhausted.arm(t));
    assert(exhausted.retire(t,0)); assert(exhausted.complete(t,Outcome::failed));
    assert(exhausted.dispatch()); assert(!exhausted.reserve({1,1,2,1}));
    std::cout<<"BOUNDARIES_PASS\n";
}
static void concurrent() {
    constexpr unsigned rounds=10000;
    ReadyTable<2> q(4); std::barrier sync(4);
    std::array<Ticket,2> tickets{}; std::optional<Ticket> stale;
    std::atomic<unsigned> published{0};
    std::array<std::thread,3> workers;
    for(unsigned w=0;w<3;++w) workers[w]=std::thread([&,w]{
        for(unsigned i=0;i<rounds;++i) {
            sync.arrive_and_wait();
            if(w==0) { for(unsigned k=0;k<2;++k) assert(q.retire(tickets[k],tickets[k].identity.wait_epoch*10+k)); }
            else if(w==1) { for(unsigned k=0;k<2;++k) assert(q.complete(tickets[k],k?Outcome::failed:Outcome::admitted)); }
            else {
                if(stale) { assert(!q.complete(*stale,Outcome::cancelled)); assert(!q.retire(*stale,0)); }
                std::array<bool,2> seen{};
                while(!seen[0] || !seen[1]) {
                    auto r=q.wait_dispatch(); assert(r);
                    auto k=r->ticket.identity.actor-1; assert(k<2 && !seen[k]);
                    assert(r->ticket==tickets[k]); assert(r->frame==r->ticket.identity.wait_epoch*10+k);
                    assert(r->outcome==(k?Outcome::failed:Outcome::admitted));
                    seen[k]=true; ++published;
                }
            }
            sync.arrive_and_wait();
        }
    });
    for(unsigned i=0;i<rounds;++i) {
        for(unsigned k=0;k<2;++k) { tickets[k]=*q.reserve({1,k+1,1,i+1}); assert(q.arm(tickets[k])); }
        assert(!q.reserve({1,3,1,i+1}));
        sync.arrive_and_wait(); sync.arrive_and_wait();
        assert((q.accounting()==std::pair<size_t,size_t>{0,0}));
        stale=tickets[0];
    }
    for(auto& w:workers)w.join();
    assert(published==2*rounds);
    std::cout<<"CONCURRENT_PASS rounds="<<rounds<<" dispatches="<<published<<" saturation_denials="<<rounds<<" stale_denials="<<2*(rounds-1)<<'\n';
}
static void arm_rollback() {
    ReadyTable<1,2> q(5);
    auto a=*q.reserve({1,1,1,1});
    assert(!q.complete(a,Outcome::admitted)); assert(!q.retire(a,0));
    assert(q.rollback(a)); assert(!q.rollback(a));
    auto b=*q.reserve(a.identity); assert(b.serial!=a.serial);
    assert(!q.arm(a)); assert(!q.complete(a,Outcome::failed));
    q.seal(); assert(!q.arm(b)); assert(q.rollback(b));
    assert((q.accounting()==std::pair<size_t,size_t>{0,0}));
    ReadyTable<1> race(6); std::barrier sync(3);
    Ticket t{}; bool armed=false, rolled=false;
    constexpr unsigned rounds=10000;
    std::thread armer([&]{for(unsigned i=0;i<rounds;++i){sync.arrive_and_wait();armed=race.arm(t);sync.arrive_and_wait();}});
    std::thread roller([&]{for(unsigned i=0;i<rounds;++i){sync.arrive_and_wait();rolled=race.rollback(t);sync.arrive_and_wait();}});
    unsigned arm_wins=0, rollback_wins=0;
    for(unsigned i=0;i<rounds;++i){
        t=*race.reserve({1,1,1,i+1});
        sync.arrive_and_wait();sync.arrive_and_wait();
        assert(armed!=rolled);
        if(armed){++arm_wins;assert(!race.rollback(t));assert(race.complete(t,Outcome::failed));assert(race.retire(t,i));assert(race.dispatch()->outcome==Outcome::failed);}
        else {++rollback_wins;assert(!race.complete(t,Outcome::admitted));assert(!race.retire(t,0));}
        assert((race.accounting()==std::pair<size_t,size_t>{0,0}));
    }
    armer.join();roller.join();
    std::cout<<"ARM_ROLLBACK_PASS rounds="<<rounds<<" armed="<<arm_wins<<" rolled="<<rollback_wins<<'\n';
}
static void notification() {
    constexpr unsigned rounds=2000;
    // Already-published work is observed without needing a future signal.
    // Late completions after seal drain before all idle workers exit.
    unsigned total=0;
    for(unsigned i=0;i<rounds;++i){
        ReadyTable<2> q(7); // isolated table lifetime; production IDs never repeat
        auto a=*q.reserve({1,1,1,1}); auto b=*q.reserve({1,2,1,1});
        assert(q.arm(a));
        if(i%2==0){assert(q.complete(a,Outcome::admitted));assert(q.retire(a,123));}
        std::barrier start(3);
        std::atomic<unsigned> delivered{0},exits{0};
        auto worker=[&]{start.arrive_and_wait();while(auto r=q.wait_dispatch()){
            assert(r->ticket==a && r->frame==123 && r->outcome==Outcome::admitted);
            ++delivered;
        } ++exits;};
        std::thread x(worker),y(worker);
        start.arrive_and_wait(); q.seal();
        assert(!q.arm(b));
        if(i%2==1){assert(q.retire(a,123));assert(q.complete(a,Outcome::admitted));}
        assert(q.rollback(b));
        x.join();y.join();
        assert(delivered==1 && exits==2);
        assert((q.accounting()==std::pair<size_t,size_t>{0,0}));
        total+=delivered;
    }
    std::cout<<"NOTIFY_PASS rounds="<<rounds<<" dispatches="<<total<<" worker_exits="<<2*rounds<<'\n';
}
int main(){boundaries();concurrent();arm_rollback();notification();}
