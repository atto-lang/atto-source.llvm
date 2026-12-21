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
template<std::size_t N> static void masks() {
    for (std::size_t mask=0;mask<(1u<<N);++mask) for(std::size_t q=1;q<=N;++q) {
        Plan p;
        std::array<std::shared_ptr<Channel>,N> src;
        std::vector<std::size_t> ready;
        for(std::size_t j=0;j<N;++j) {
            src[j]=channel();
            if(mask&(1u<<j)){
                need(src[j]->try_write(static_cast<int>(j)-2));
                ready.push_back(j);
            }
        }
        p.put_combination(7,src,q);
        auto w=p.select_live();
        if (ready.size()<q) need(w->pending() && w->cancel());
        else {
            const auto& r=w->result().value();
            need(r.count==q && r.key==7 && r.version==1);
            for(std::size_t j=0;j<q;++j) {
                need(r.parts[j].index==ready[j]);
                need(r.parts[j].value==static_cast<int>(ready[j])-2);
            }
            ready.erase(ready.begin(),ready.begin()+q);
        }
        for(std::size_t j=0;j<N;++j){
            need(!src[j]->pending_readers());
            need(src[j]->size()==std::size_t(std::find(ready.begin(),ready.end(),j)!=ready.end()));
        }
    }
}
static void group_edits() {
    Plan p;
    auto a=channel(),b=channel(),c=channel(),d=channel();
    p.put_combination(1,std::array{a,b},2);
    auto pinned=p.select(), live=p.select_live();
    auto u=d->subscribe_readable_advisory([](const auto&){});
    auto v=d->subscribe_readable_advisory([](const auto&){});
    must_overflow([&]{p.put_combination(1,std::array{b,c,d},2);});
    need(p.version()==1 && !c->pending_readers() && b->pending_readers()==2);
    need(u.close() && v.close());
    need(a->try_write(3) && !live->pump() && a->size()==1);
    p.put_combination(1,std::array{b,c},2);
    need(b->try_write(5) && c->try_write(6) && live->pump());
    need(live->result()->parts[1].value==6 && live->result()->version==2);
    need(!pinned->pump() && a->size()==1);
    need(b->close() && !pinned->pump() && pinned->exhausted() && !pinned->pending());
    need(a->size()==1 && !a->pending_readers() && !b->pending_readers());
    try {p.put_combination(1,std::array{a,a},1);need(false);} catch(const std::invalid_argument&) {}
    need(p.version()==2);
    p.put(2,d);
    auto w=p.select_live();
    need(d->try_write(9) && w->pump() && w->result()->key==2);
}
static void competing_groups() {
    for(int i=0;i<128;++i) {
        auto a=channel(), b=channel();
        need(a->try_write(12) && b->try_write(30));
        std::barrier start(2);
        std::array<int,2> won{};
        auto compete=[&](int k) {
            Plan p;
            p.put_combination(1,k ? std::array{a,b} : std::array{b,a},2);
            start.arrive_and_wait();
            auto w=p.select_live();
            if(w->result()){
                const auto& r=*w->result();
                need(r.count==2 && r.parts[0].value+r.parts[1].value==42);
                won[k]=1;
            } else need(w->cancel());
        };
        std::thread peer(compete,1);
        compete(0);
        peer.join();
        need(won[0]+won[1]==1 && !a->size() && !b->size());
        need(!a->pending_readers() && !b->pending_readers());
    }
}
static void policies() {
    Plan p;
    auto a=channel(), b=channel(), c=channel();
    p.put_combination(1,std::array{a,b},2,{0,0,0,0,1});
    need(a->try_write(1) && a->try_write(2));
    auto miss=p.select_live();
    need(miss->cancel() && b->try_write(3) && b->try_write(4));
    need(p.select()->result()->count==2);
    p.put(2,c);
    auto w=p.select_live();
    need(w->pending() && a->size()==1 && b->size()==1);
    need(p.remove(2) && w->exhausted());
    p.put_combination(1,std::array{a,b},1,{1,20,0,0,0});
    need(p.select()->result()->count==1);
    p.put(2,c);
    auto delayed=p.select_live();
    if (delayed->pending()) {
        need(delayed->delay_ms().has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(*delayed->delay_ms()+2));
        need(delayed->notified() && delayed->pump());
    }
    need(delayed->result()->parts[0].value==4);
    need(!a->pending_readers() && !b->pending_readers() && !c->pending_readers());
}
static void arm_retirement() {
    using Tight = oreslang::runtime::NativeDynamicI64ReadPlan<1,1,4,2>;
    auto a=std::make_shared<Tight::Channel>();
    auto b=std::make_shared<Tight::Channel>();
    auto c=std::make_shared<Tight::Channel>();
    Tight p;
    p.put_combination(1,std::array{a,b},2,{0,0,0,0,1});
    p.put(2,c);
    need(a->try_write(1) && b->try_write(2));
    need(p.select()->result()->key==1);
    auto w=p.select_live();
    need(!a->pending_readers() && !b->pending_readers());
    p.put(3,a);
    need(a->pending_readers()==1 && a->try_write(0));
    need(w->notified() && w->pump() && w->result()->index==2);
    need(p.remove(3));
    p.put_combination(1,std::array{a,b},2);
    auto y=p.select_live();
    need(b->close() && !y->pump() && y->pending());
    need(!a->pending_readers() && !b->pending_readers());
    p.put(3,a);
    need(a->try_write(-1) && y->notified() && y->pump());
    need(y->result()->key==3);
}
static void rejected_edit_signal() {
    Plan p;
    auto a=channel(), b=channel(), c=channel();
    p.put(1,a);
    auto w=p.select_live();
    auto h1=c->subscribe_readable_advisory([](const auto&){});
    auto h2=c->subscribe_readable_advisory([](const auto&){});
    need(b->try_write(5));
    must_overflow([&]{ p.put_combination(2,std::array{b,c},1); });
    need(!w->notified() && b->size()==1 && !b->pending_readers());
    need(h1.close() && h2.close() && a->try_write(4));
    need(w->notified() && w->pump() && w->result()->key==1);
}
static void overflow_before_sibling() {
    Plan p;
    auto a=channel(), b=channel(), c=channel();
    p.put_combination(1,std::array{a,b},1,{0,0,0,std::numeric_limits<std::int64_t>::max(),0});
    p.put(2,c);
    need(p.select_live()->cancel()); // initialize the monotonic clock before the first commit
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    need(a->try_write(1) && p.select()->result()->key==1);
    need(c->try_write(42));
    auto w=p.select_live();
    need(!w->pending() && !w->exhausted() && !w->result());
    need(w->policy_error()==oreslang::ReadyDeadlineKind::out_of_range);
    need(c->size()==1 && !a->pending_readers() && !b->pending_readers() && !c->pending_readers());
}
int main() {
    overflow_before_sibling();
    rejected_edit_signal(); arm_retirement();
    policies();
    competing_groups();
    std::cout<<"COMPOUND_SELECT_PASS reversed_order_races=128\n";
    masks<2>(); masks<3>(); masks<4>(); masks<5>(); masks<6>(); group_edits();
    pinned_live(); rollback(); fair_and_close(); histories(); producer_race();
    std::cout<<"NATIVE_LIVE_PLAN_PASS histories=16807 races=256\n";
}
