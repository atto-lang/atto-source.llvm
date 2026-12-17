#include "oreslang/runtime/NativeTimedCombinationWait.hpp"
#include <cassert>
#include <iostream>
using C=oreslang::runtime::NativeSelectableI64Channel<2>;
using W=oreslang::runtime::NativeTimedCombinationWait<2,3,2>;
using Q=oreslang::runtime::NativeTimerQueue;
using S=C::CombinationStatus;
int main(){
    Q queue(2),foreign(2);
    C a,b,c,d;
    W first({&a,&b},2,{1,10,0,0,0},queue);
    W second({&c,&d},2,{1,15,0,0,0},queue);
    for(auto* x:{&a,&b,&c,&d})assert(x->try_write(1)&&x->try_write(2));
    assert(first.pump(0).wait.outcome.result.status==S::Value);
    assert(second.pump(0).wait.outcome.result.status==S::Value);
    auto x=first.pump(1),y=second.pump(1);
    assert(x.timer&&y.timer&&queue.outstanding()==2);
    assert(first.pump(2).timer->handle==x.timer->handle);
    assert(queue.poll_atto(9,2).empty());
    assert(!first.notify_timer(*x.timer,10)); // not polled
    auto other=foreign.arm_after_atto(0,10);
    auto fr=foreign.poll_atto(10,1);
    assert(fr.size()==1&&!first.notify_timer(fr[0],10));
    assert(foreign.claim_delivery(other));
    auto due=queue.poll_atto(10,2);assert(due.size()==1);
    auto forged=due[0];forged.deadline_ns=9;
    assert(!first.notify_timer(forged,10)&&!first.notify_timer(due[0],9));
    assert(!second.notify_timer(due[0],10));
    assert(first.notify_timer(due[0],10)&&!first.notify_timer(due[0],10));
    assert(a.size()==1&&b.size()==1&&queue.outstanding()==1);
    assert(first.pump(10).wait.outcome.result.status==S::Value);
    auto stale=queue.poll_atto(15,1);assert(stale.size()==1);
    second.close();assert(queue.outstanding()==0);
    assert(!second.notify_timer(stale[0],15)&&c.size()==1&&d.size()==1);
    assert(a.try_write(3)&&b.try_write(4));
    auto next=first.pump(11);assert(next.timer&&!(next.timer->handle==x.timer->handle));
    assert(!first.notify_timer(due[0],20));
    assert(first.pump(20).wait.outcome.result.status==S::Value&&queue.outstanding()==0);
    {
        Q limited(1); C p,q,r,s;
        W one({&p,&q},2,{1,10,0,0,0},limited);
        W two({&r,&s},2,{1,10,0,0,0},limited);
        for(auto* ch:{&p,&q,&r,&s})assert(ch->try_write(1)&&ch->try_write(2));
        assert(one.pump(0).wait.outcome.result.status==S::Value);
        assert(two.pump(0).wait.outcome.result.status==S::Value);
        assert(one.pump(1).timer);
        bool denied=false;try{(void)two.pump(1);}catch(const std::length_error&){denied=true;}
        assert(denied&&r.size()==1&&s.size()==1);
        one.close();assert(two.pump(1).timer&&limited.outstanding()==1);
        two.close();assert(limited.outstanding()==0);
    }
    std::cout<<"NATIVE_TIMED_COMBINATION_PASS\n";
}
