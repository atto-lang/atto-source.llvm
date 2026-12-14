#include "oreslang/runtime/ActorSlabTemporalHeap.hpp"
#include <array>
#include <barrier>
#include <cstdlib>
#include <cstdio>
#include <thread>
using namespace oreslang::runtime;
using H=ActorSlabTemporalHeap;
#define CHECK(x) do { if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::abort();} } while(0)
static ActorSlabHeapConfig config(){
    ActorSlabHeapConfig c;c.reserve_bytes=65536;c.budget_bytes=65536;c.commit_granule=4096;c.handle_capacity=2;c.handle_generation_bits=3;return c;
}
int main(){
    unsigned cases=0,denied=0,throws=0;
    for(bool same:{false,true})for(auto outer:{H::Mode::read,H::Mode::write})
    for(auto inner:{H::Mode::read,H::Mode::write})for(int action:{0,1,2})for(bool unwind:{false,true}){
        H h(config(),4096);auto a=h.allocate(4),b=h.allocate(4);CHECK(a&&b);
        auto target=same?*a:*b;
        bool admit=!same||(outer==H::Mode::read&&inner==H::Mode::read),caught=false;
        std::optional<H::LoanView> xcopy,ycopy;
        std::array<std::byte,1> out{},v{std::byte{42}},zero{};
        try {
            CHECK(h.with_loan(*a,outer,[&](H::LoanView x){
                xcopy=x;if(outer==H::Mode::write)CHECK(x.write(0,v));else CHECK(!x.write(0,v));
                bool ok=h.with_loan(target,inner,[&](H::LoanView y){
                    ycopy=y;if(inner==H::Mode::write)CHECK(y.write(0,v));else CHECK(!y.write(0,v));
                    if(action==1)CHECK(h.destroy(target));
                    if(action==2)h.stop();
                    CHECK(x.read(0,out)&&out==(outer==H::Mode::write?v:zero));
                    CHECK(y.read(0,out)&&out==(inner==H::Mode::write?v:zero));
                    if(unwind)throw 37;
                });
                CHECK(ok==admit);if(!ok)++denied;
                CHECK(x.read(0,out));
                if(ycopy)CHECK(!ycopy->read(0,out)&&!ycopy->write(0,v));
            }));
        }catch(int n){CHECK(n==37);caught=true;++throws;}
        CHECK(caught==(admit&&unwind));
        CHECK(xcopy&&!xcopy->read(0,out)&&!xcopy->write(0,v));
        CHECK(bool(ycopy)==admit);if(ycopy)CHECK(!ycopy->read(0,out)&&!ycopy->write(0,v));
        CHECK(h.stats().slab_live==std::size_t(admit&&action==2?0:admit&&action==1?1:2));
        h.stop();CHECK(h.stats().slab_live==0&&!h.stats().poisoned);++cases;
    }
    CHECK(cases==48&&denied==18&&throws==15);
    for(unsigned i=0;i<100;++i){
        H h(config(),4096);auto a=h.allocate(1);CHECK(a);
        std::barrier start(2),after(2);std::thread worker;
        std::array<std::byte,1> value{static_cast<std::byte>(i)};
        CHECK(h.with_loan(*a,H::Mode::write,[&](H::LoanView v){
            CHECK(v.write(0,value));
            worker=std::thread([&,v]{
                std::array<std::byte,1> out{};
                start.arrive_and_wait();
                bool read=v.read(0,out);if(read)CHECK(out==value);
                after.arrive_and_wait();
                CHECK(!v.read(0,out)&&!v.write(0,value));
            });
            h.stop();start.arrive_and_wait();
        }));
        after.arrive_and_wait();worker.join();CHECK(h.stats().slab_live==0&&!h.stats().poisoned);
    }
    std::puts("CPP_LEXICAL_SCOPE_PASS cases=48 denied=18 unwind=15 revoke_races=100");
}
