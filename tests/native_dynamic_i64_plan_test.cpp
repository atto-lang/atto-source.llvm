#include "oreslang/runtime/NativeDynamicI64ReadPlan.hpp"
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <thread>

using Plan = oreslang::runtime::NativeDynamicI64ReadPlan<2,2,3,3>;
using Channel = Plan::Channel;
auto channel() { return std::make_shared<Channel>(); }
static void need(bool ok) { if (!ok) std::abort(); }
template<class F> void must_overflow(F f) {
    try { f(); } catch (const std::overflow_error&) { return; }
    std::abort();
}

static void pinned_live() {
    Plan p;
    auto a=channel(), b=channel();
    p.put(7,a);
    auto old=p.select(), live=p.select_live();
    need(p.remove(7) && !p.remove(7));
    need(a->pending_readers()==1);
    p.put(7,b);
    need(b->try_write(43) && a->try_write(10));
    need(live->notified() && old->notified());
    need(live->pump() && old->pump());
    const auto& now=live->result().value();
    const auto& first=old->result().value();
    need(now.key==7 && now.version==3 && first.version==1);
    need(now.read.value-first.read.value+now.key+now.version-first.version==42);
    need(!live->cancel() && !old->pump());
    need(!a->pending_readers() && !b->pending_readers());
}

static void rollback() {
    Plan p;
    auto a=channel(), b=channel();
    p.put(1,a);
    auto first=p.select_live(), second=p.select_live();
    for (int i=0;i<1000;i++) p.put(1,a);
    auto held=b->subscribe_readable_advisory([](const auto&){});
    need(b->try_write(-9));
    must_overflow([&]{ p.put(2,b); });
    need(p.version()==1001 && a->pending_readers()==2);
    need(b->pending_readers()==1 && b->size()==1);
    need(first->cancel() && !first->cancel());
    p.put(2,b);
    need(second->result().value().read.value==-9);
    need(!a->pending_readers() && held.close() && !b->pending_readers());
    need(p.remove(1) && p.remove(2));
    auto x=p.select_live(), y=p.select_live(), z=p.select_live();
    must_overflow([&]{ p.select_live(); });
    need(x->cancel() && y->cancel() && z->cancel());
}

static void fair_and_close() {
    Plan p;
    auto a=channel();
    p.put(0,a); p.put(1,a);
    need(a->try_write(0) && a->try_write(-1));
    for(int i=0;i<2;i++){
        auto w=p.select_live();
        need(w->result().value().key==i && w->result()->read.value==-i);
    }
    auto eof=p.select_live();
    need(a->close() && eof->notified() && eof->pump());
    need(eof->result()->read.status==Channel::ReadStatus::Eof);
    need(!a->pending_readers());
    Plan::Handle abandoned;
    auto b=channel();
    {
        Plan q; q.put(1,b); abandoned=q.select_live();
    }
    need(!abandoned->pending() && !abandoned->result() && !b->pending_readers());
}

static void histories() {
    using Single = oreslang::runtime::NativeDynamicI64ReadPlan<1,2,3,3>;
    auto make=[] { return std::make_shared<Single::Channel>(); };
    auto busy=make();
    auto u=busy->subscribe_readable_advisory([](const auto&){});
    auto v=busy->subscribe_readable_advisory([](const auto&){});
    for (int h=0;h<16807;h++) {
        Single p;
        auto w=p.select_live();
        std::array sources{make(),make()};
        std::array<std::vector<int>,2> queues;
        int key=-1, code=h;
        bool pending=true;
        std::uint64_t version=0;
        for(int step=0;step<5;step++){
            const int op=code%7;
            code/=7;
            if(op<2) {
                p.put(42,sources[op]); key=op; ++version;
            } else if(op==2) {
                need(p.remove(42)==(key!=-1));
                if(key!=-1) ++version;
                key=-1;
            } else if(op<5) {
                const int k=op-3;
                const bool room=queues[k].empty();
                need(sources[k]->try_write(step-2)==room);
                if(room) queues[k].push_back(step-2);
            } else if(op==5) {
                need(w->cancel()==pending); pending=false;
            } else if(pending) must_overflow([&]{p.put(42,busy);});
            else need(!w->cancel());
            if(w->notified()) w->pump();
            if(pending && key!=-1 && !queues[key].empty()) {
                const auto& r=w->result().value();
                need(r.key==42 && r.index==0 && r.version==version);
                need(r.read.value==queues[key].front());
                queues[key].erase(queues[key].begin());
                pending=false;
            }
            need(p.version()==version && w->pending()==pending);
            for(int k=0;k<2;k++){
                need(sources[k]->size()==queues[k].size());
                need(sources[k]->pending_readers()==std::size_t(pending && key==k));
            }
        }
    }
    need(u.close() && v.close());
}

static void producer_race() {
    for(int round=0;round<256;round++){
        Plan p;
        auto a=channel(), b=channel();
        p.put(1,a);
        auto w=p.select_live();
        std::barrier start(2);
        std::thread writer([&]{start.arrive_and_wait();need(a->try_write(11));});
        start.arrive_and_wait();
        p.put(1,b);
        writer.join();
        need(a->size()==1 && !a->pending_readers());
        need(!w->pump() && b->try_write(22) && w->notified() && w->pump());
        need(w->result()->version==2 && w->result()->read.value==22);
        need(!b->pending_readers());
    }
}
int main() {
    pinned_live(); rollback(); fair_and_close(); histories(); producer_race();
    std::cout<<"NATIVE_LIVE_PLAN_PASS histories=16807 races=256\n";
}
