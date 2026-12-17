#include "oreslang/runtime/NativeSelectableI64Future.hpp"
#include "oreslang/runtime/NativeSelectableI64Channel.hpp"
#include "oreslang/runtime/NativeSelectArbiter.hpp"
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>
using Future=oreslang::runtime::NativeSelectableI64Future<4>;
using Channel=oreslang::runtime::NativeSelectableI64Channel<1,4>;
using Arbiter=oreslang::runtime::NativeSelectArbiter<2>;

struct CopyProbe {
    Future* future;
    bool* deny;
    int* copies;
    int* calls;
    CopyProbe(Future& f,bool& d,int& c,int& n):future(&f),deny(&d),copies(&c),calls(&n){}
    CopyProbe(const CopyProbe& x):future(x.future),deny(x.deny),copies(x.copies),calls(x.calls) {
        ++*copies;
        (void)future->status(); // must not re-enter a held endpoint mutex
        if (*deny) throw std::runtime_error("copy denied");
    }
    void operator()(const Future::Subscription& s) const {
        ++*calls;
        Future::Result r;
        assert(future->try_commit(s,r));
        assert(r.status==Future::Status::Value && r.value==42);
    }
};
struct DestructorProbe {
    Future* future;
    int* drops;
    ~DestructorProbe() { (void)future->status(); ++*drops; }
};
static void callback_lifetime() {
    Future f;
    bool deny=false;int copies=0,calls=0,drops=0;
    CopyProbe cb(f,deny,copies,calls);
    auto s=f.subscribe_ready(cb);
    assert(copies>=1 && s.active());
    deny=true;
    assert(f.resolve(42)); // completion must not copy arbitrary callback code
    assert(calls==1 && !s.active() && f.pending_waiters()==0);
    Future pending;
    auto ptr=std::shared_ptr<DestructorProbe>(new DestructorProbe{&pending,&drops});
    auto p=pending.subscribe_ready([ptr](const Future::Subscription&){});
    ptr.reset();
    assert(p.close() && drops==1 && pending.pending_waiters()==0);
    Future ready;
    assert(ready.resolve(42));
    auto retained=ready.subscribe_ready_advisory([](const Future::Subscription&){});
    assert(retained.active());
    Future::Result r;
    assert(ready.try_commit(retained,r) && r.value==42);
    assert(!retained.active());
}
static void mixed_history(int mode, bool early) {
    Future f;
    Channel c;
    Arbiter arb;
    auto fr=arb.register_case(0), cr=arb.register_case(1);
    Future::Result fv;
    Channel::ReadResult cv;
    int fw=0,cw=0;
    auto complete=[&] {
        if(mode==1)assert(f.cancel());
        else if(mode==2)assert(f.fail(std::make_exception_ptr(std::runtime_error("fault"))));
        else assert(f.resolve(42));
    };
    if(early && mode<3)complete();
    if(early && mode==3)assert(c.try_write(17));
    if(early && mode==4)assert(arb.cancel());
    auto fs=f.subscribe_ready([&](const Future::Subscription& s){
        Future::Result r;
        if(fr.try_win_if([&]{return f.try_commit(s,r);})) {fv=r;++fw;}
    });
    fr.arm([fs]{(void)fs.close();});
    auto cs=c.subscribe_readable([&](const Channel::Subscription& s){
        Channel::ReadResult r;
        Channel::NotificationBatch batch;
        if(cr.try_win_if([&]{return c.try_commit_read(s,r,batch);})) {cv=r;++cw;}
        batch.dispatch();
    });
    cr.arm([cs]{(void)cs.close();});
    if(mode<3) {
        if(!early)complete();
        assert(c.try_write(17));
        assert(arb.winner()==0 && fw==1 && cw==0);
        assert(fv.status==(mode==1?Future::Status::Cancelled:mode==2?Future::Status::Failed:Future::Status::Value));
        assert(c.try_read()==17);
    } else if(mode==3) {
        if(!early)assert(c.try_write(17));
        assert(f.resolve(42));
        assert(arb.winner()==1 && fw==0 && cw==1 && cv.value==17);
        assert(!c.try_read());
    } else {
        if(!early)assert(arb.cancel());
        assert(f.resolve(42) && c.try_write(17));
        assert(!arb.winner() && fw==0 && cw==0 && c.try_read()==17);
    }
    assert(f.pending_waiters()==0 && c.pending_readers()==0 && arb.unarmed_loser_count()==0);
    // A fresh independent observation still sees the immutable Future result.
    Future::Result again;
    auto observer=f.subscribe_ready([&](const Future::Subscription& s){assert(f.try_commit(s,again));});
    assert(!observer.active() && again.status==f.status());
}

static void mixed_race() {
    unsigned future_wins=0,channel_wins=0,cancel_wins=0;
    for(unsigned round=0;round<2048;++round) {
        Future f;
        Channel c;
        Arbiter arb;
        auto fr=arb.register_case(0),cr=arb.register_case(1);
        Future::Result fv;
        Channel::ReadResult cv;
        int fw=0,cw=0;
        auto fs=f.subscribe_ready([&](const Future::Subscription& s){
            Future::Result r;
            if(fr.try_win_if([&]{return f.try_commit(s,r);})) {fv=r;++fw;}
        });
        fr.arm([fs]{(void)fs.close();});
        auto cs=c.subscribe_readable([&](const Channel::Subscription& s){
            Channel::ReadResult r;
            Channel::NotificationBatch batch;
            if(cr.try_win_if([&]{return c.try_commit_read(s,r,batch);})) {cv=r;++cw;}
            batch.dispatch();
        });
        cr.arm([cs]{(void)cs.close();});
        std::atomic<unsigned> ready{0};
        std::atomic<bool> start{false};
        auto gate=[&]{
            ready.fetch_add(1,std::memory_order_release);
            while(!start.load(std::memory_order_acquire)) std::this_thread::yield();
        };
        bool cancelled=false;
        std::thread producer([&]{gate();assert(f.resolve(42));});
        std::thread writer([&]{gate();assert(c.try_write(17));});
        std::thread canceller([&]{gate();cancelled=arb.cancel();});
        while(ready.load(std::memory_order_acquire)!=3) std::this_thread::yield();
        start.store(true,std::memory_order_release);
        producer.join();writer.join();canceller.join();
        assert(f.pending_waiters()==0 && c.pending_readers()==0 && arb.unarmed_loser_count()==0);
        auto w=arb.winner();
        if(w==0) {
            ++future_wins;
            assert(!cancelled && fw==1 && cw==0 && fv.value==42 && c.try_read()==17);
        } else if(w==1) {
            ++channel_wins;
            assert(!cancelled && fw==0 && cw==1 && cv.value==17 && !c.try_read());
        } else {
            ++cancel_wins;
            assert(cancelled && fw==0 && cw==0 && c.try_read()==17);
        }
        Future::Result again;
        auto receipt=f.subscribe_ready([&](const Future::Subscription& s){assert(f.try_commit(s,again));});
        assert(!receipt.active() && again.status==Future::Status::Value && again.value==42);
    }
    assert(future_wins+channel_wins+cancel_wins==2048);
    std::printf("MIXED_SELECT_RACE_PASS rounds=2048 future=%u channel=%u cancel=%u\n",future_wins,channel_wins,cancel_wins);
}


static void late_attachment_races() {
    // A producer can publish readiness between subscribe and arbiter arm.
    // Exercise every winner, with the losing registrations still unarmed.
    for(unsigned round=0;round<384;++round) {
        Future f;
        Channel c;
        Arbiter arb;
        auto fr=arb.register_case(0),cr=arb.register_case(1);
        Future::Result fv;
        Channel::ReadResult cv;
        int fw=0,cw=0;
        auto fs=f.subscribe_ready([&](const Future::Subscription& s){
            Future::Result r;
            if(fr.try_win_if([&]{return f.try_commit(s,r);})) {fv=r;++fw;}
        });
        auto cs=c.subscribe_readable([&](const Channel::Subscription& s){
            Channel::ReadResult r;
            Channel::NotificationBatch batch;
            if(cr.try_win_if([&]{return c.try_commit_read(s,r,batch);})) {cv=r;++cw;}
            batch.dispatch();
        });
        const auto mode=round%3;
        std::atomic<bool> terminal{false};
        std::thread first([&]{
            if(mode==0)assert(f.resolve(42));
            else if(mode==1)assert(c.try_write(17));
            else assert(arb.cancel());
            terminal.store(true,std::memory_order_release);
        });
        std::thread late_arm([&]{
            while(!terminal.load(std::memory_order_acquire))std::this_thread::yield();
            fr.arm([fs]{(void)fs.close();});
            cr.arm([cs]{(void)cs.close();});
        });
        first.join();late_arm.join();
        // Late arm must retire the loser without consuming its endpoint.
        assert(f.pending_waiters()==0 && c.pending_readers()==0 && arb.unarmed_loser_count()==0);
        if(mode!=0)assert(f.resolve(42));
        if(mode!=1)assert(c.try_write(17));
        if(mode==0)assert(arb.winner()==0 && fw==1 && cw==0 && fv.value==42 && c.try_read()==17);
        else if(mode==1)assert(arb.winner()==1 && fw==0 && cw==1 && cv.value==17 && !c.try_read());
        else assert(!arb.winner() && fw==0 && cw==0 && c.try_read()==17);
        Future::Result again;
        auto receipt=f.subscribe_ready([&](const Future::Subscription& s){assert(f.try_commit(s,again));});
        assert(!receipt.active() && again.value==42);
    }
    std::puts("MIXED_SELECT_LATE_ARM_PASS histories=384 future=128 channel=128 cancel=128");
}

int main(){
    callback_lifetime();
    for(int mode=0;mode<5;++mode)for(bool early:{false,true})mixed_history(mode,early);
    std::puts("FUTURE_CALLBACK_AND_MIXED_SELECT_PASS histories=10");
    mixed_race();
    late_attachment_races();
}
