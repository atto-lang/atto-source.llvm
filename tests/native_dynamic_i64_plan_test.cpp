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
    unsigned wakes=0;
    need(w->park([&]() noexcept { ++wakes; }));
    auto h1=c->subscribe_readable_advisory([](const auto&){});
    auto h2=c->subscribe_readable_advisory([](const auto&){});
    need(b->try_write(5));
    must_overflow([&]{ p.put_combination(2,std::array{b,c},1); });
    need(!wakes && !w->notified() && b->size()==1 && !b->pending_readers());
    need(h1.close() && h2.close() && a->try_write(4));
    need(wakes==1 && w->notified() && w->pump() && w->result()->key==1);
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
template<class C,class V> concept Writable = requires(C c, V v) { c.try_write(v); };
using Flag=Plan::Input<bool>;
using Amount=Plan::Input<std::int64_t>;
static_assert(!Writable<Flag,int> && !Writable<Amount,bool>);
static void typed_groups() {
    Plan p;
    Flag flag;
    Amount amount, backup;
    p.put_typed(7,2,amount,flag,backup);
    auto w=p.select_live();
    need(flag.try_write(false) && !w->pump());
    need(backup.try_write(std::int64_t{43}) && w->pump());
    const auto& r=w->result().value();
    need(!r.member(0) && !std::get<bool>(r.member(1).value()));
    need(std::get<std::int64_t>(r.member(2).value())==43);
    try { (void)r.member(64); need(false); } catch(const std::out_of_range&) {}
    need(r.parts[0].index==1 && r.parts[1].index==2);
    need(std::get<std::int64_t>(r.payload(1))+(std::get<bool>(r.payload(0))?1:-1)==42);
    try { (void)r.payload(2); need(false); } catch(const std::out_of_range&) {}
    auto alias=flag;
    try { p.put_typed(7,1,flag,alias); need(false); } catch(const std::invalid_argument&) {}
    need(p.version()==1);
    auto snapshot=p.select();
    auto live=p.select_live();
    p.put_typed(7,2,flag,amount);
    need(amount.try_write(std::int64_t{41}) && flag.try_write(true));
    need(live->pump());
    need(std::get<bool>(live->result()->payload(0)));
    need(std::get<std::int64_t>(live->result()->payload(1))==41);
    need(amount.try_write(std::int64_t{1}) && flag.try_write(false));
    need(snapshot->pump());
    need(std::get<std::int64_t>(snapshot->result()->payload(0))==1);
    need(!std::get<bool>(snapshot->result()->payload(1)));
    p.put_typed(7,1,flag,amount);
    need(flag.try_write(false) && amount.try_write(std::int64_t{42}));
    auto any=p.select();
    need(!std::get<bool>(any->result()->payload(0)) && amount.size()==1);
    need(std::get<std::int64_t>(p.select()->result()->payload(0))==42);
    std::cout<<"TYPED_SELECT_HOST_PASS\n";
}
static void paused_groups() {
    Plan p;
    Flag flag;
    Amount amount;
    p.put_typed(7,2,flag,amount);
    auto snapshot=p.select(), live=p.select_live();
    need(p.disable(7) && !p.disable(7) && !p.enable(8));
    need(p.version()==2 && p.size()==1 && p.contains(7));
    try { (void)p.select(); need(false); } catch(const std::logic_error&) {}
    need(flag.try_write(false) && amount.try_write(std::int64_t{42}));
    need(!live->pump() && live->pending() && snapshot->pump());
    need(flag.try_write(true) && amount.try_write(std::int64_t{41}));
    need(p.enable(7) && live->result()->version==3);
    need(std::get<bool>(live->result()->payload(0)));
    auto next=p.select_live();
    need(p.clear() && !p.clear() && !p.contains(7) && next->pending());
    need(flag.try_write(false) && !next->pump());
    p.put_typed(9,1,amount,flag);
    need(next->result()->key==9 && !std::get<bool>(next->result()->payload(0)));
    need(p.disable(9));
    auto cancelled=p.select_live();
    cancelled->cancel();
    need(p.enable(9) && !cancelled->pending() && !cancelled->result());
}
static void atomic_edits() {
    Plan p;
    auto old=channel(), mid=channel(), last=channel();
    p.put(1,old);
    auto x=p.select_live(), y=p.select_live();
    auto held=last->subscribe_readable_advisory([](const auto&){});
    need(mid->try_write(99) && last->try_write(42));
    auto batch=[&](Plan& d) { d.clear(); d.put(2,mid); d.put(2,last); };
    must_overflow([&]{ p.edit(batch); });
    need(p.version()==1 && old->pending_readers()==2 && last->pending_readers()==1);
    need(mid->size()==1 && last->size()==1 && x->pending() && y->pending());
    try { p.edit([&](Plan& d){ d.clear(); p.remove(1); }); need(false); }
    catch(const std::logic_error&) {}
    try { p.edit([](Plan& d){ d.select_live(); }); need(false); }
    catch(const std::logic_error&) {}
    need(!p.edit([](Plan& d){ d.remove(999); }) && p.version()==1);
    need(y->cancel() && held.close());
    auto snapshot=p.select();
    need(p.edit(batch) && p.version()==2 && x->result().value().read.value==42);
    need(mid->size()==1 && old->try_write(7) && snapshot->pump());
    need(snapshot->result()->version==1 && !old->pending_readers());
}
static void send_arms() {
    using W=Channel::WriteStatus;
    Plan p;
    auto a=channel(), stop=channel();
    p.put(1,a);
    auto live=p.select_live(), pinned=p.select();
    p.put_write(1,a,0);
    need(live->result().value().write==W::Written && pinned->pump());
    need(pinned->result()->read.value==0 && !pinned->result()->write);
    need(a->try_write(1) && a->try_write(2));
    auto w=p.select_live();
    need(a->pending_writers()==1 && !w->pump());
    p.edit([&](Plan& d){ d.put_write(1,a,42); d.put(2,stop); });
    need(a->try_read_result().value==1 && w->notified() && w->pump());
    need(w->result()->write==W::Written && a->try_read_result().value==2);
    need(a->try_read_result().value==42 && !a->pending_writers());
    need(a->try_write(3) && a->try_write(4));
    auto loser=p.select_live();
    need(stop->try_write(1) && loser->pump() && loser->result()->key==2);
    need(!a->pending_writers() && a->size()==2);
    auto cancelled=p.select_live();
    need(cancelled->cancel() && !a->pending_writers());
    auto closed=p.select_live();
    need(a->close() && closed->notified() && closed->pump());
    need(closed->result()->write==W::Closed && a->size()==2 && !a->pending_writers());
    for (int n=0;n<128;++n) {
        Plan q;
        auto b=channel();
        need(b->try_write(1) && b->try_write(2));
        q.put_write(1,b,42);
        auto wait=q.select_live();
        std::barrier gate(2);
        std::thread reader([&]{gate.arrive_and_wait(); need(b->try_read_result().value==1);});
        gate.arrive_and_wait();
        if (n%2) need(wait->cancel());
        else wait->pump();
        reader.join();
        if (wait->pending()) need(wait->notified() && wait->pump());
        need(b->try_read_result().value==2 && b->size()==(n%2?0u:1u));
        if (!(n%2)) need(b->try_read_result().value==42);
        need(!b->pending_writers());
    }
    std::cout<<"SEND_SELECT_PASS races=128\n";
}
static void logical_capacity() {
    using C=oreslang::runtime::NativeSelectableI64Channel<256,4>;
    for (auto n:{0,257}) {
        try { C invalid(n); need(false); } catch (const std::invalid_argument&) {}
    }
    C a(1), b(2);
    for (int i=0;i<600;++i) {
        need(a.try_write(i) && !a.try_write(i+1));
        need(b.try_write(i+1) && b.try_write(i+2));
        C::NotificationBatch s,d;
        need(C::try_transfer_deferred(a,b,s,d)==C::TransferStatus::DestinationFull);
        need(b.try_read_result().value==i+1);
        need(b.try_write_batch(std::array<std::int64_t,2>{1,2})==C::WriteStatus::WouldBlock);
        need(C::try_transfer_deferred(a,b,s,d)==C::TransferStatus::Transferred);
        s.dispatch(); d.dispatch();
        need(b.try_read_result().value==i+2 && b.try_read_result().value==i);
    }
    Plan p;
    auto c=std::make_shared<Channel>(1);
    need(c->try_write(5));
    int wakes=0;
    auto sub=c->subscribe_writable([&](const auto&){++wakes;});
    need(!wakes);
    p.put_write(1,c,42);
    auto w=p.select();
    need(w->pending() && c->try_read_result().value==5 && wakes==1);
    need(sub.close() && w->notified() && w->pump() && c->try_read_result().value==42);
    need(c->try_write(1) && c->close() && c->try_write_result(2)==Channel::WriteStatus::Closed);
}
static void timer_arms() {
    using namespace std::chrono;
    Plan p;
    auto start=steady_clock::now();
    p.put_after(1,15);
    auto pinned=p.select();
    p.remove(1);
    while (pinned->pending()) {
        auto delay=pinned->delay_ms();
        need(delay.has_value());
        std::this_thread::sleep_for(milliseconds(*delay));
        need(pinned->notified() && pinned->pump());
    }
    need(pinned->result()->timeout && steady_clock::now()-start>=milliseconds(15));
    p.put_after(1,60000);
    auto live=p.select_live();
    p.remove(1);
    need(live->pending() && !live->delay_ms() && !live->notified());
    p.put_after(2,60000);
    need(live->delay_ms().has_value());
    p.disable(2);
    need(!live->delay_ms() && live->pending());
    p.put_after(3,0);
    need(live->result().value().key==3 && live->result()->timeout);
    need(p.select()->result().value().key==3);
    p.remove(3); p.enable(2);
    auto cancelled=p.select();
    need(cancelled->cancel() && !cancelled->delay_ms() && !cancelled->notified());
    try {p.put_after(1,60001); need(false);} catch(const std::invalid_argument&) {}
    std::cout<<"CAPACITY_TIMER_PASS wraps=600\n";
}
static void arm_handles() {
    Plan p,q;
    auto a=channel();
    p.put(7,a); q.put(7,a);
    auto first=p.arm_handle(7);
    auto pinned=p.select();
    need(!p.remove_arm(q.arm_handle(7)) && !p.remove_arm(p.arm_handle(99)));
    p.disable(7); p.enable(7);
    need(p.arm_handle(7)==first);
    p.edit([&](Plan& d){d.remove(7); d.put(7,a);});
    need(!p.remove_arm(first) && p.version()==4 && p.contains(7));
    auto second=p.arm_handle(7);
    try { p.edit([&](Plan& d){d.put(7,a); throw 42;}); } catch(int) {}
    need(p.remove_arm(second) && !p.remove_arm(second));
    need(a->try_write(42) && pinned->pump() && pinned->result()->read.value==42);
}
static void variable_groups() {
    std::vector<std::shared_ptr<Channel>> channels;
    for (unsigned n=1;n<=65;++n) {
        channels.push_back(channel());
        Plan p;
        if (n==1 || n==65) {
            try { p.put_group(1,channels,1); need(false); } catch(const std::invalid_argument&) {}
            need(!p.size());
            continue;
        }
        const unsigned q=(n+1)/2;
        p.put_group(1,channels,q);
        auto w=p.select_live();
        for (unsigned i=n-q;i<n;++i) {
            need(channels[i]->try_write(i));
            need(w->pump()==(i+1==n));
        }
        const auto& r=w->result().value();
        need(r.count==q);
        for (unsigned j=0;j<q;++j)
            need(r.parts[j].index==n-q+j && r.parts[j].value==n-q+j);
        for (const auto& ch:channels) need(!ch->size() && !ch->pending_readers());
    }
    std::array<Channel*,4> src{channels[0].get(),channels[1].get(),channels[0].get(),nullptr};
    std::array<Channel::NotificationBatch,4> notifications;
    need(channels[0]->try_write(42));
    need(Channel::try_read_group_deferred(std::span(src).first(2),1,std::span(notifications).first(2)).values[0]==42);
    notifications[0].dispatch();
    for (auto width:{0,1,3,4}) {
        try { Channel::try_read_group_deferred(std::span(src).first(width),1,std::span(notifications).first(width)); need(false); }
        catch (const std::invalid_argument&) {}
    }
    std::cout<<"VARIABLE_GROUPS_PASS widths=63\n";
}
static void scheduler_parking() {
    std::atomic<unsigned> wakes{0};
    auto enqueue=[&]() noexcept { ++wakes; };
    Plan p;
    auto a=channel(), b=channel();
    auto live=p.select_live();
    need(live->park(enqueue));
    try { live->park(enqueue); need(false); } catch (const std::logic_error&) {}
    p.put_after(1,60000);
    need(wakes==1 && live->delay_ms() && live->park(enqueue));
    p.edit([&](Plan& d){ d.remove(1); d.put(2,a); });
    need(wakes==2 && !live->delay_ms() && live->park(enqueue));
    auto pinned=p.select();
    need(pinned->park(enqueue));
    p.put(2,b);
    need(wakes==3 && live->park(enqueue));
    need(a->try_write(7) && wakes==4 && pinned->pump());
    need(live->cancel() && wakes==5 && !live->park(enqueue));
    need(b->try_write(8) && wakes==5);
    p.put(3,a);
    auto done=p.select();
    need(!done->park(enqueue) && wakes==5);
    need(b->try_write(9) && b->try_write(10));
    p.put_write(2,b,11);
    auto sender=p.select();
    need(sender->park(enqueue) && wakes==5);
    need(b->try_read_result().value==9 && wakes==6 && sender->pump());
    need(sender->result()->write==Channel::WriteStatus::Written);
    p.remove(2);
    need(p.select()->park(enqueue)); // dropping the final handle settles its ticket
    need(wakes==7 && !a->pending_readers());
    auto early=p.select();
    need(a->try_write(12) && early->park(enqueue) && wakes==8 && early->pump());

    for (unsigned i=0;i<256;++i) {
        Plan group;
        auto x=channel(), y=channel();
        group.put_combination(1,std::array{x,y},2);
        auto w=group.select();
        wakes=0;
        std::barrier start(3);
        std::thread first([&]{ start.arrive_and_wait(); need(x->try_write(1)); });
        std::thread second([&]{ start.arrive_and_wait(); need(y->try_write(2)); });
        start.arrive_and_wait();
        need(w->park(enqueue));
        first.join();
        second.join();
        need(wakes==1 && w->pump() && w->result()->count==2);
    }
    std::cout<<"PARK_PASS concurrent_pairs=256\n";
}
static void rendezvous() {
    auto lane=std::make_shared<Plan::Lane>();
    auto a=std::make_shared<Channel>(lane), b=channel();
    Plan send(lane), read(lane), foreign(std::make_shared<Plan::Lane>());
    try { foreign.put(1,a); need(false); } catch (const std::invalid_argument&) {}
    try { foreign.put_combination(1,std::array{b,a},1); need(false); } catch (const std::invalid_argument&) {}
    need(!a->try_write(9) && !a->size());
    send.put_write(1,a,42);
    read.put(2,a);
    auto first=send.select();
    auto second=send.select();
    unsigned wakes=0;
    need(first->park([&]() noexcept { ++wakes; }));
    need(!a->try_read() && !a->size() && !wakes);
    auto r=read.select();
    need(wakes==1 && r->result()->read.value==42 && first->result()->write==Channel::WriteStatus::Written);
    need(second->pending() && second->cancel() && !a->pending_writers());
    auto pinned=read.select(), live=read.select_live();
    read.put(2,b);
    need(send.select()->result()->key==1 && pinned->result()->read.value==42 && live->pending());
    auto waiting=send.select_live();
    try { read.edit([&](Plan& d){ d.put(2,a); throw 7; }); } catch (int) {}
    need(waiting->pending() && live->pending());
    read.put(2,a);
    need(live->result()->version==read.version() && waiting->result()->key==1);
    send.put(3,a);
    auto self=send.select();
    need(self->pending() && self->cancel());
    send.remove(3);
    send.put(3,b);
    auto loser=send.select();
    need(b->try_write(5) && loser->pump() && loser->result()->key==3);
    need(!a->pending_writers() && read.select()->pending());
    send.remove(3);
    for (int i=0;i<128;++i) {
        auto ch=std::make_shared<Channel>(lane);
        send.put_write(1,ch,i);
        read.put(2,ch);
        auto reader=read.select();
        std::barrier gate(2);
        std::thread closer([&]{gate.arrive_and_wait(); ch->close();});
        gate.arrive_and_wait();
        auto writer=send.select();
        closer.join();
        if (reader->pending()) need(reader->pump());
        if (writer->pending()) need(writer->pump());
        auto value=reader->result()->read;
        if (writer->result()->write==Channel::WriteStatus::Written)
            need(value.status==Channel::ReadStatus::Value && value.value==i);
        else need(writer->result()->write==Channel::WriteStatus::Closed && value.status==Channel::ReadStatus::Eof);
        need(!ch->size() && !ch->pending_readers() && !ch->pending_writers());
    }
    std::cout<<"RENDEZVOUS_PASS close_races=128\n";
}
static void multi_rendezvous() {
    using P=oreslang::runtime::NativeDynamicI64ReadPlan<1,5,4,4>;
    auto lane=std::make_shared<P::Lane>();
    for (unsigned mask=0;mask<512;++mask) for (unsigned q=1;q<=3;++q) {
        std::array<std::shared_ptr<P::Channel>,3> cs;
        for (auto& c:cs) c=std::make_shared<P::Channel>(lane);
        std::array<P,3> plans{P(lane),P(lane),P(lane)};
        std::array<P::Handle,3> writers;
        for (unsigned i=0;i<3;++i) {
            for (unsigned j=0;j<3;++j) if (mask&(1u<<(3*i+j)))
                plans[i].put_write(j,cs[j],3*i+j);
            writers[i]=plans[i].select_live();
        }
        auto possible=[&](auto&& self,unsigned j,unsigned left,unsigned used)->bool {
            if (!left) return true;
            if (j==3) return false;
            for (unsigned i=0;i<3;++i) if (!(used&(1u<<i)) && (mask&(1u<<(3*i+j))) &&
                self(self,j+1,left-1,used|(1u<<i))) return true;
            return self(self,j+1,left,used);
        };
        P p(lane);
        p.put_combination(1,cs,q);
        auto w=p.select();
        need(bool(w->result())==possible(possible,0,q,0));
        unsigned used=0;
        if (auto& r=w->result()) {
            need(r->count==q);
            for (unsigned k=0;k<q;++k) {
                auto [j,v]=r->parts[k];
                need(v>=0 && v<9 && unsigned(v)%3==j && (mask&(1u<<v)));
                need(!k || r->parts[k-1].index<j);
                need(!(used&(1u<<(v/3))));
                used|=1u<<(v/3);
            }
        } else need(w->cancel());
        for (unsigned i=0;i<3;++i) {
            need(writers[i]->cancel()==!(used&(1u<<i)));
            if (used&(1u<<i)) need(writers[i]->result()->write==P::Channel::WriteStatus::Written);
        }
        for (auto& c:cs) need(!c->pending_readers() && !c->pending_writers() && !c->size());
    }
    auto a=std::make_shared<P::Channel>(lane),b=std::make_shared<P::Channel>(lane);
    P read(lane),left(lane),right(lane);
    read.put_combination(1,std::array{a,b},2);
    auto w=read.select_live();
    unsigned wakes=0;
    need(w->park([&]() noexcept { ++wakes; }));
    left.put_write(1,a,1); left.put_write(2,b,2);
    auto x=left.select();
    need(w->pending() && x->pending() && !wakes);
    auto y=right.select_live();
    right.put_write(3,a,40);
    need(wakes==1 && w->result()->parts[0].value==40 && w->result()->parts[1].value==2);
    need(x->result()->key==2 && y->result()->key==3);
    for (int round=0;round<64;++round) {
        auto u=std::make_shared<P::Channel>(lane),v=std::make_shared<P::Channel>(lane);
        P receivers(lane),one(lane),two(lane);
        receivers.put_combination(1,std::array{u,v},2);
        one.put_write(2,u,40);
        two.put_write(3,v,2);
        auto r=receivers.select(), s=one.select();
        std::barrier gate(2);
        std::thread closer([&]{ gate.arrive_and_wait(); v->close(); });
        gate.arrive_and_wait();
        auto t=two.select();
        closer.join();
        if (t->pending()) t->pump();
        if (r->pending()) r->pump();
        if (r->result()) {
            need(r->result()->count==2 && s->result() && t->result());
            need(s->result()->write==P::Channel::WriteStatus::Written &&
                 t->result()->write==P::Channel::WriteStatus::Written);
        } else {
            need(r->exhausted() && t->result() && t->result()->write==P::Channel::WriteStatus::Closed);
            need(s->pending() && s->cancel());
        }
        need(!u->pending_writers() && !v->pending_writers() && !u->pending_readers() && !v->pending_readers());
    }
    std::vector<std::shared_ptr<P::Channel>> sources;
    std::vector<std::unique_ptr<P>> owners;
    std::vector<P::Handle> senders;
    for (int i=0;i<64;++i) {
        sources.push_back(std::make_shared<P::Channel>(lane));
        owners.push_back(std::make_unique<P>(lane));
        owners.back()->put_write(3,sources.back(),i);
        senders.push_back(owners.back()->select());
    }
    read.put_group(1,sources,64);
    auto wide=read.select();
    need(wide->result() && wide->result()->count==64);
    for (int i=0;i<64;++i) need(senders[i]->result() && wide->result()->parts[i].value==i);
    std::cout<<"MULTI_RENDEZVOUS_PASS graphs=1536\n";
}
static void mixed_groups() {
    auto lane=std::make_shared<Plan::Lane>();
    for (unsigned queues=1;queues<7;++queues) for (unsigned ready=0;ready<8;++ready)
    for (unsigned q=1;q<=3;++q) {
        Plan p(lane);
        std::array<std::shared_ptr<Channel>,3> cs;
        std::array<Plan,3> sends{Plan(lane),Plan(lane),Plan(lane)};
        std::array<Plan::Handle,3> waits;
        unsigned available=0;
        for (unsigned i=0;i<3;++i) {
            cs[i]=(queues&(1u<<i)) ? channel() : std::make_shared<Channel>(lane);
            if (!(ready&(1u<<i))) continue;
            ++available;
            if (queues&(1u<<i)) need(cs[i]->try_write(i));
            else {
                sends[i].put_write(1,cs[i],i);
                waits[i]=sends[i].select();
            }
        }
        p.put_combination(1,cs,q);
        auto r=p.select();
        need(bool(r->result())==(available>=q));
        if (r->pending()) need(r->cancel());
        unsigned rank=0;
        for (unsigned i=0;i<3;++i) {
            const bool offered=ready&(1u<<i);
            const bool won=offered && available>=q && rank<q;
            if (won) {
                const auto& part=r->result()->parts[rank++];
                need(part.index==i && part.value==i);
            }
            if (waits[i]) need(waits[i]->cancel()==!won);
            else if (offered) need(cs[i]->size()==unsigned(!won));
            need(!cs[i]->pending_readers() && !cs[i]->pending_writers());
        }
    }
    // A released queue slot may wake a writer only after both winners retire.
    auto a=channel(),z=std::make_shared<Channel>(lane);
    need(a->try_write(40) && a->try_write(7));
    Plan reader(lane),sender(lane);
    reader.put_combination(1,std::array{a,z},2);
    auto r=reader.select();
    int wakes=0;
    auto sub=a->subscribe_writable([&](const auto&){
        ++wakes;
        need(r->result() && !a->pending_readers() && !z->pending_writers());
    });
    sender.put_write(2,z,2);
    auto w=sender.select();
    need(wakes==1 && w->result() && sub.close() && a->try_read().value()==7);
    for (int i=0;i<64;++i) {
        auto b=channel(), c=std::make_shared<Channel>(lane);
        need(b->try_write(42));
        reader.put_combination(1,std::array{c,b},2);
        sender.put_write(2,c,0);
        auto group=reader.select_live();
        std::barrier gate(2);
        std::thread closer([&]{gate.arrive_and_wait(); c->close();});
        gate.arrive_and_wait();
        auto offer=sender.select();
        closer.join();
        if (group->pending()) group->pump();
        if (offer->pending()) offer->pump();
        if (group->result()) need(!b->size() && offer->result()->write==Channel::WriteStatus::Written);
        else need(group->exhausted() && b->try_read().value()==42 && offer->result()->write==Channel::WriteStatus::Closed);
    }
    std::cout<<"MIXED_GROUP_PASS masks=144 close_races=64\n";
}
int main() {
    mixed_groups();
    multi_rendezvous();
    rendezvous();
    scheduler_parking();
    variable_groups();
    arm_handles();
    logical_capacity(); timer_arms();
    send_arms();
    atomic_edits();
    paused_groups();
    typed_groups();
    overflow_before_sibling();
    rejected_edit_signal(); arm_retirement();
    policies();
    competing_groups();
    std::cout<<"COMPOUND_SELECT_PASS reversed_order_races=128\n";
    masks<2>(); masks<3>(); masks<4>(); masks<5>(); masks<6>(); group_edits();
    pinned_live(); rollback(); fair_and_close(); histories(); producer_race();
    std::cout<<"NATIVE_LIVE_PLAN_PASS histories=16807 races=256\n";
}
