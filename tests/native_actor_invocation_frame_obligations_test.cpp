#include "oreslang/runtime/ActorInvocationFrames.hpp"
#include <cstdio>
#include <cstdlib>
using F=oreslang::runtime::ActorInvocationFrames<2,4,64,128>;
using S=F::Status;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"line %d: %s\n",__LINE__,#x); std::abort(); } } while(0)
int main() {
    unsigned cases=0;
    for(unsigned n=1;n<=4;++n)for(unsigned d=0;d<n;++d)for(unsigned mask=1;mask<4;++mask) {
        F f(7,1); F::Token t{7,1,1,1,0}; F::FrameRef refs[4]{};
        CHECK(f.bind(t)==S::Ok&&f.enter(t)==S::Ok);
        for(unsigned i=0;i<n;++i) {
            CHECK(f.push(t,8,refs[i])==S::Ok);
            std::uint8_t v=static_cast<std::uint8_t>(i+10);
            CHECK(f.write(t,refs[i],0,&v,1)==S::Ok);
        }
        F::Obligation pin{},cleanup{},denied{},new_pin{};
        if(mask&1) CHECK(f.retain(t,refs[d],F::ObligationKind::Pin,pin)==S::Ok);
        if(mask&2) CHECK(f.retain(t,refs[d],F::ObligationKind::Cleanup,cleanup)==S::Ok);
        CHECK(f.suspend(t)==S::Ok);
        CHECK(f.release(t,(mask&1)?pin:cleanup)==S::NotRunning);
        CHECK(f.enter_for_cleanup(t)==S::Ok);
        CHECK(f.retire_after_guest_exit(t,true)==S::Busy);
        CHECK(f.snapshot().charged_bytes==8*n&&f.snapshot().live_frames==n);
        CHECK(f.retain(t,refs[d],F::ObligationKind::Pin,denied)==S::NotRunning);
        std::uint8_t v=77;
        CHECK(f.read(t,refs[n-1],0,&v,1)==S::NotRunning&&v==77);
        if(mask&1) {
            auto forged=pin;forged.ticket++;
            CHECK(f.release(t,forged)==S::Stale);
            CHECK(f.release(t,pin)==S::Ok);
            CHECK(f.release(t,pin)==S::Stale);
        }
        if(mask&2) {
            CHECK(f.retire_after_guest_exit(t,true)==S::Busy);
            CHECK(f.release(t,cleanup)==S::Ok);
        }
        CHECK(f.retire_after_guest_exit(t,true)==S::Ok);
        CHECK(f.snapshot().live_frames==0&&f.snapshot().charged_bytes==0);
        F::Token next{7,1,2,2,0};F::FrameRef fresh{};
        CHECK(f.bind(next)==S::Ok&&f.enter(next)==S::Ok&&f.push(next,8,fresh)==S::Ok);
        CHECK(f.read(next,fresh,0,&v,1)==S::Ok&&v==0);
        CHECK(f.retain(next,fresh,F::ObligationKind::Pin,new_pin)==S::Ok);
        CHECK(f.release(next,(mask&1)?pin:cleanup)==S::NoFrame);
        CHECK(f.pop(next,fresh)==S::Busy);
        CHECK(f.release(next,new_pin)==S::Ok);
        CHECK(f.pop(next,fresh)==S::Ok&&f.retire_after_guest_exit(next)==S::Ok);
        ++cases;
    }
    CHECK(cases==30);
    std::puts("INVOCATION_FRAME_OBLIGATIONS_PASS cases=30");
}
