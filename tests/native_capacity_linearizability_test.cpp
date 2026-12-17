// Actual native continuation-fence capacity/retirement histories.
// Independent serial oracle, one execution loan plus one queued ticket initially.
// Execution leases are never accessed concurrently by multiple threads.
#include "oreslang/runtime/NativeSelectContinuationFence.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <thread>

using Fence = oreslang::runtime::NativeSelectContinuationFence<2>;
using Status = Fence::AdmissionStatus;
void require(bool ok) { if (!ok) std::abort(); }
struct Event { unsigned begin=0,end=0; bool accepted=false; };
bool linearizable(const std::array<Event,3>& events,unsigned final_debt) {
    std::array<unsigned,3> order{0,1,2};
    do {
        bool ok=true;
        for(unsigned i=0;i<3;++i) for(unsigned j=i+1;j<3;++j)
            if(events[order[j]].end<events[order[i]].begin) ok=false;
        unsigned debt=2;
        for(auto i:order) {
            const bool accepted=i==2?debt>0:debt<2;
            if(accepted!=events[i].accepted) ok=false;
            if(accepted) { if(i==2) --debt; else ++debt; }
        }
        if(ok&&debt==final_debt) return true;
    } while(std::next_permutation(order.begin(),order.end()));
    return false;
}
unsigned history(unsigned mode,unsigned round) {
    Fence f(1), foreign(1);
    auto old=f.register_continuation(1);
    auto execution=f.try_claim(old);
    require(execution.valid());
    auto queued=f.register_continuation(1);
    auto alien=foreign.register_continuation(1);
    require(f.pending_tickets()==1&&f.executing()==1);
    require(f.try_register_continuation(1).status==Status::capacity_exhausted);
    std::array<Fence::Ticket,2> admitted;
    std::array<Event,3> events{};
    std::atomic<unsigned> clock{0}, admission_done{0};
    std::atomic<bool> retired{false};
    std::barrier start(3);
    std::array<std::thread,3> workers;
    for(unsigned i=0;i<3;++i) workers[i]=std::thread([&,i] {
        start.arrive_and_wait();
        if(mode==1&&i!=2) while(!retired.load()) std::this_thread::yield();
        if(mode==2&&i==2) while(admission_done.load()!=2) std::this_thread::yield();
        auto& e=events[i];
        e.begin=clock.fetch_add(1);
        for(unsigned j=0;j<(round+7*i)%5;++j) std::this_thread::yield();
        if(i==2) e.accepted=execution.close();
        else {
            auto a=f.try_register_continuation(1);
            require(a.status==Status::accepted||a.status==Status::capacity_exhausted);
            e.accepted=a.status==Status::accepted;
            admitted[i]=std::move(a.ticket);
        }
        e.end=clock.fetch_add(1);
        if(i==2) retired.store(true); else admission_done.fetch_add(1);
    });
    for(auto& w:workers) w.join();
    const unsigned debt=static_cast<unsigned>(f.pending_tickets()+f.executing());
    require(events[2].accepted&&f.executing()==0);
    require(linearizable(events,debt));
    const unsigned count=unsigned(admitted[0].active())+unsigned(admitted[1].active());
    require(debt==1+count&&count<=1&&queued.active());
    if(mode==1) require(count==1);
    if(mode==2) require(count==0);
    // Old ticket is from this same generation; the free-list slot may have
    // been reused. Foreign tickets and duplicate old receipts cannot claim it.
    require(!f.try_claim(old).valid()&&!old.close());
    require(!f.try_claim(alien).valid()&&alien.active());
    require(queued.active()&&f.pending_tickets()==debt);
    for(unsigned i=0;i<2;++i) require(admitted[i].active()==events[i].accepted);
    require(!execution.close());
    for(auto& t:admitted) if(t.active()) { auto e=f.try_claim(t);require(e.valid());require(e.close()); }
    require(queued.close());
    require(f.pending_tickets()==0&&f.executing()==0);
    require(f.close()&&f.retirement_ready());
    require(f.try_register_continuation(1).status==Status::closed);
    require(alien.close()&&foreign.close()&&foreign.retirement_ready());
    unsigned overlaps=0;
    for(unsigned i=0;i<3;++i) for(unsigned j=i+1;j<3;++j)
        if(events[i].begin<events[j].end&&events[j].begin<events[i].end) ++overlaps;
    return overlaps;
}
void oracle_controls() {
    const std::array<Event,3> impossible{{{0,4,true},{1,5,true},{2,3,true}}};
    require(!linearizable(impossible,3));
    const std::array<Event,3> bad_order{{{0,1,true},{2,3,false},{4,5,true}}};
    require(!linearizable(bad_order,2));
    const std::array<Event,3> good{{{2,3,true},{4,5,false},{0,1,true}}};
    require(linearizable(good,2));
}
int main() {
    oracle_controls();
    unsigned histories=0,overlaps=0;
    for(unsigned mode=0;mode<3;++mode) for(unsigned round=0;round<128;++round) {
        overlaps+=history(mode,round);++histories;
    }
    require(overlaps>0);
    std::cout<<"NATIVE_CAPACITY_LINEARIZABILITY_PASS histories="<<histories<<" operations="<<3*histories<<" overlapping_pairs="<<overlaps<<" negative_controls=2 positive_controls=1\n";
}
