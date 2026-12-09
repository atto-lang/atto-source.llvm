// Bounded reference refinement only; no production or weak-memory proof.
// Preserve the shared Forge/LLVM reference blob and exercise its actual methods.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type"
#define main reference_history_entry_not_called
#include "continuation_cas_history.cpp"
#undef main
#pragma GCC diagnostic pop
#include <deque>
#include <stdexcept>

namespace {
constexpr std::array<Op,6> operations{Pin,Release0,Release1,Retire,Reclaim,Close};
constexpr std::array<Fault,3> faults{Replay,EarlyReclaim,LatePin};
void need(bool ok,const char* message) { if(!ok) throw std::runtime_error(message); }
// Compute the encoding independently rather than relying on the shared pack helper.
unsigned encode(const Spec& s) {
    const unsigned phase=s.reclaimed?3:s.retired?2:1;
    const unsigned mask=unsigned(s.pins.contains(0))+2*unsigned(s.pins.contains(1));
    return phase+4*s.issued+16*mask+64*unsigned(s.closed);
}
void invariant(const Spec& s) {
    need(s.issued<=2,"issuance bound");
    for(auto pin:s.pins) need(pin<s.issued,"unissued pin");
    need(!s.reclaimed||(s.retired&&s.pins.empty()),"reclaimed with live pin");
    need(s.encoded()==encode(s),"shared encoding mismatch");
}
void transitions() {
    std::deque<Spec> pending{Spec{}};
    std::set<unsigned> seen{encode(pending.front())};
    std::array<unsigned,3> detected{};
    unsigned count=0;
    while(!pending.empty()) {
        const Spec before=pending.front();pending.pop_front();invariant(before);
        for(auto op:operations) {
            Spec after=before;const int expected=after.run(op);invariant(after);
            need(after.issued>=before.issued,"issuance regressed");
            need(!before.closed||after.closed,"closure regressed");
            need(!before.retired||after.retired,"retirement regressed");
            need(!before.reclaimed||after.reclaimed,"reclamation regressed");
            need(expected!=-1||encode(before)==encode(after),"denial changed state");
            Ledger candidate;candidate.word.store(encode(before));
            const int result=candidate.run(op);
            need(result==expected&&candidate.word.load()==encode(after),"candidate transition mismatch");
            ++count;
            for(unsigned i=0;i<faults.size();++i) {
                Ledger mutant;mutant.word.store(encode(before));
                const int mutated=mutant.run(op,faults[i]);
                detected[i]+=unsigned(mutated!=expected||mutant.word.load()!=encode(after));
            }
            if(seen.insert(encode(after)).second)pending.push_back(after);
        }
    }
    need(seen.size()==34&&count==204,"unexpected state-space size");
    need(detected==std::array<unsigned,3>{20,8,3},"mutation sensitivity changed");
    std::cout<<"CAS_TRANSITIONS_PASS states="<<seen.size()<<" transitions="<<count
             <<" replay="<<detected[0]<<" early_reclaim="<<detected[1]<<" late_pin="<<detected[2]<<'\n';
}
void histories() {
    unsigned count=0;
    for(unsigned code=0;code<46656;++code) { // every length-six word over six operations
        unsigned digits=code;
        Spec spec;Ledger candidate;std::array<Event,6> h{};
        for(unsigned i=0;i<h.size();++i) {
            const auto op=operations[digits%operations.size()];digits/=operations.size();
            const int expected=spec.run(op);const int observed=candidate.run(op);
            need(observed==expected,"ordered history result");
            h[i]={op,2*i,2*i+1,observed};
        }
        const auto final=candidate.word.load();
        need(final==encode(spec)&&linearizable(h,final),"ordered history rejected");
        auto wrong=h;wrong[0].result=wrong[0].result==-1?1:-1;
        need(!linearizable(wrong,final),"wrong return accepted");
        need(!linearizable(h,final^64),"wrong closure accepted");
        ++count;
    }
    // Swap the two release outcomes. With overlapping intervals the swapped
    // order is possible; after the first release returns it is impossible.
    std::array<Event,6> h{{{Pin,0,1,0},{Release0,2,3,-1},{Release0,4,5,1},
        {Retire,6,7,1},{Reclaim,8,9,1},{Close,10,11,1}}};
    const unsigned final=3+4+64;
    need(!linearizable(h,final),"real-time precedence ignored");
    h[1].end=5;h[2].begin=3;h[2].end=4;
    need(linearizable(h,final),"valid overlapping history denied");
    std::cout<<"CAS_ORDERED_HISTORIES_PASS histories="<<count<<" wrong_return="<<count
             <<" wrong_final="<<count<<" precedence_controls=2\n";
}
}
int main() {
    try { transitions();histories(); }
    catch(const std::exception& e) { std::cerr<<e.what()<<'\n';return 1; }
}
