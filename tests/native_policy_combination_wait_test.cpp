#include "oreslang/runtime/NativePolicyCombinationWait.hpp"
#include <cassert>
#include <iostream>
#include <thread>
using C=oreslang::runtime::NativeSelectableI64Channel<2,2>;
using W=oreslang::runtime::NativePolicyCombinationWait<2,3,2,2>;
using S=C::CombinationStatus;
int main(){
    {
        C a,b; W w({&a,&b},2,{1,10,0,0,0});
        assert(a.try_write(1));
        auto first=w.pump(0);assert(first.outcome.result.status==S::Miss&&first.readiness);
        assert(!first.readiness->ready()&&a.pending_readers()==1&&b.pending_readers()==1);
        assert(b.try_write(2)&&first.readiness->ready());
        assert(a.size()==1&&b.size()==1);
        std::thread owner([&]{auto s=w.pump(0);assert(s.outcome.result.status==S::Value&&s.outcome.result.values[1]==2);});
        owner.join();assert(first.readiness->retired()&&a.pending_readers()==0&&b.pending_readers()==0);
        assert(a.try_write(3)&&b.try_write(4));
        auto timer=w.pump(9);assert(timer.outcome.next_tick==10&&!timer.readiness);
        assert(a.size()==1&&b.size()==1&&w.pump(10).outcome.result.status==S::Value);
        auto pending=w.pump(20);assert(pending.readiness&&!pending.readiness->ready());
        w.close();assert(pending.readiness->retired()&&a.pending_readers()==0&&b.pending_readers()==0);
        assert(a.try_write(5)&&b.try_write(6));
        bool denied=false;try{(void)w.pump(20);}catch(const std::logic_error&){denied=true;}
        assert(denied&&a.size()==1&&b.size()==1);
    }
    {
        C a,b; auto x=b.subscribe_readable([](const auto&){});auto y=b.subscribe_readable([](const auto&){});
        W w({&a,&b},2,{0,0,0,0,0});
        bool denied=false;try{(void)w.pump(0);}catch(const std::overflow_error&){denied=true;}
        assert(denied&&a.pending_readers()==0&&b.pending_readers()==2);
        assert(x.close()&&y.close());
        auto s=w.pump(0);assert(s.readiness&&a.pending_readers()==1);
        b.close();assert(s.readiness->ready()&&w.pump(0).outcome.result.status==S::Exhausted);
        assert(a.pending_readers()==0&&b.pending_readers()==0);
    }
    for(int i=0;i<512;++i){
        C a,b; W w({&a,&b},2,{0,0,0,0,0});assert(a.try_write(7));
        std::thread writer([&]{assert(b.try_write(8));});
        auto s=w.pump(0);writer.join();
        if(s.readiness){assert(s.readiness->ready());s=w.pump(0);}
        assert(s.outcome.result.status==S::Value&&s.outcome.result.values[0]==7&&s.outcome.result.values[1]==8);
        assert(a.pending_readers()==0&&b.pending_readers()==0);
    }
    std::cout<<"NATIVE_COMBINATION_WAIT_PASS races=512\n";
}
