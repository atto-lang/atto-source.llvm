// Host regression: actual heap release plus TreeLedger, not actor runtime integration.
#include "CbcTreeLedgerV1.hpp"
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
using L=atto_cbc_v1::TreeLedger<1,1,2>;
static void require(bool b){if(!b)std::abort();}
struct Backing {
    L& ledger; std::atomic<unsigned>& destroyed;
    std::unique_ptr<unsigned[]> bytes=std::make_unique<unsigned[]>(32);
    Backing(L& l,std::atomic<unsigned>& d):ledger(l),destroyed(d){}
    ~Backing(){bytes.reset();require(ledger.status(0)->active>0);++destroyed;}
};
class Cleanup {
    enum class Phase {live,claimed,releasing,released,refunded};
    L& ledger_; L::Handle receipt_; std::unique_ptr<Backing> backing_;
    std::mutex gate_; Phase phase_=Phase::live; bool cancelled_=false;
public:
    Cleanup(L& l,L::Handle h,std::unique_ptr<Backing> b):ledger_(l),receipt_(h),backing_(std::move(b)){}
    ~Cleanup(){require(phase_==Phase::refunded);}
    bool cancel(){std::lock_guard lock(gate_);if(cancelled_||phase_==Phase::refunded)return false;cancelled_=true;return true;}
    bool release(bool fail_before_release){
        std::unique_ptr<Backing> local;
        {
            std::lock_guard lock(gate_);
            if(phase_!=Phase::live&&phase_!=Phase::claimed)return false;
            phase_=Phase::releasing;
            if(fail_before_release){phase_=Phase::claimed;return false;}
            local=std::move(backing_);
        }
        require(bool(local));local.reset(); // real destructor outside cleanup gate
        std::lock_guard lock(gate_);require(phase_==Phase::releasing);phase_=Phase::released;return true;
    }
    bool refund(){
        std::lock_guard lock(gate_);
        if(phase_!=Phase::released)return false;
        if(!ledger_.retire(receipt_))return false;
        phase_=Phase::refunded;return true;
    }
};
template<class A,class B> void race(A a,B b){
    std::barrier start(3);
    std::thread t([&]{start.arrive_and_wait();a();});
    std::thread u([&]{start.arrive_and_wait();b();});
    start.arrive_and_wait();t.join();u.join();
}
int main(){
    constexpr unsigned iterations=128;
    for(unsigned i=0;i<iterations;++i){
        L l({0},{{{1}}});std::atomic<unsigned> destroyed{0};
        auto backing=std::make_unique<Backing>(l,destroyed);auto h=l.reserve(0,{1});require(bool(h));
        Cleanup c(l,*h,std::move(backing));
        require(c.cancel()&&!c.cancel()&&!c.refund());
        require(!c.release(true)&&destroyed==0&&l.used()[0][0]==1);
        require(!c.refund()&&l.status(0)->active==1);
        require(l.close_subtree(0)&&l.wait_until_drained(0,L::Clock::now())==L::Drain::pending);
        bool a=false,b=false;
        race([&]{a=c.release(false);},[&]{b=c.release(false);});
        require(a!=b&&destroyed==1&&l.used()[0][0]==1&&l.status(0)->active==1);
        require(l.wait_until_drained(0,L::Clock::now())==L::Drain::pending);
        a=b=false;race([&]{a=c.refund();},[&]{b=c.refund();});
        require(a!=b&&destroyed==1&&l.used()[0][0]==0&&!l.retire(*h));
        require(l.wait_until_drained(0,L::Clock::now())==L::Drain::drained);
    }
    for(unsigned i=0;i<iterations;++i){
        L l({0},{{{1}}});std::atomic<unsigned> destroyed{0};
        auto backing=std::make_unique<Backing>(l,destroyed);auto h=l.reserve(0,{0});require(bool(h));
        Cleanup c(l,*h,std::move(backing));require(l.close_subtree(0));
        require(l.used()[0][0]==0&&l.wait_until_drained(0,L::Clock::now())==L::Drain::pending);
        bool released=false,refunded=false;
        race([&]{released=c.release(false);},[&]{refunded=c.refund();});
        require(released&&destroyed==1);
        if(!refunded){require(l.status(0)->active==1);require(l.wait_until_drained(0,L::Clock::now())==L::Drain::pending);require(c.refund());}
        require(!c.refund()&&!c.release(false)&&!l.retire(*h));
        require(l.wait_until_drained(0,L::Clock::now())==L::Drain::drained);
    }
    std::printf("CBC_NATIVE_CLEANUP_PASS scenarios=%u races=%u destructors=%u\n",2*iterations,3*iterations,2*iterations);
}
