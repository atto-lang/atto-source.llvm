#include "ActorRetirementLedgerV1.hpp"
#include <cstdlib>
#include <iostream>
#include <stdexcept>
using namespace atto::host;
static void check(bool ok){if(!ok)std::abort();}
template<class F> static void denied(F f){bool hit=false;try{f();}catch(const std::logic_error&){hit=true;}check(hit);}
int main(){
    unsigned cases=0;
    for(unsigned mode=0;mode<4;++mode)for(unsigned n=0;n<64;++n){
        ActorRetirementLedgerV1 p(3,128);
        auto expect=[&](std::size_t h,std::size_t a,std::size_t i,std::size_t c,std::size_t q,std::size_t bytes,bool closing,bool retired){
            auto s=p.retirement_debt();
            check(s.capacity==3&&s.free+h+a+i+c+q==3);
            check(s.handlers==h&&s.allocating==a&&s.io==i&&s.cancel_requested==c&&s.callbacks==q&&s.used_bytes==bytes);
            check(s.closing==closing&&s.retired==retired&&s.can_retire()==(closing&&s.free==3&&bytes==0));
        };
        auto h=p.begin_handler();expect(1,0,0,0,0,0,false,false);
        if(mode&1)p.close();
        // Closing excludes new root handlers, NOT children of live handlers.
        // A closed ledger is therefore not yet a monotone drain rank.
        auto io=p.launch_io(h,n+1);
        if(!(mode&1))p.close();
        expect(1,0,1,0,0,n+1,true,false);
        denied([&]{p.begin_handler();});check(!p.try_retire());
        if(mode&2){check(p.request_cancel(io));check(!p.request_cancel(io));expect(1,0,0,1,0,n+1,true,false);}
        p.finish_handler(h);check(!p.try_retire());
        p.complete_io(io);expect(0,0,0,0,1,n+1,true,false);check(!p.try_retire());
        p.start_callback(io);expect(1,0,0,0,0,n+1,true,false);check(!p.try_retire());
        p.finish_handler(io);expect(0,0,0,0,0,0,true,false);
        check(p.try_retire());expect(0,0,0,0,0,0,true,true);
        denied([&]{p.complete_io(io);});denied([&]{p.launch_io(h,1);});
        ++cases;
    }
    check(cases==256);
    std::cout<<"RETIREMENT_DEBT_PASS cases=256 guest=no\n";
}
