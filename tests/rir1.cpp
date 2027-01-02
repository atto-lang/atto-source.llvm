// Link with C object emitted from RIR1 a01 s20 x32 w03.
#include "oreslang/runtime/ReversibleScalarTurnV1.h"
#include <cassert>
extern "C" void forward(uint64_t*);
extern "C" void inverse(uint64_t*);
using namespace oreslang::runtime;

int main() {
    uint64_t r[4]={UINT64_MAX,2,0,5};
    forward(r);
    assert(r[0]==UINT64_MAX-5 && r[1]==2 && r[2]==UINT64_MAX && r[3]==1);
    inverse(r);
    assert(r[0]==UINT64_MAX && r[1]==2 && r[2]==0 && r[3]==5);
    ReversibleScalarTurnV1<2,4> actor(7);
    uint64_t state[4]={7,2,3,1};
    forward(state);
    // Explicit signed interpretation without implementation-defined narrowing.
    const int64_t candidate=state[0]<=INT64_MAX ? int64_t(state[0]) : -1-int64_t(~state[0]);
    assert(candidate==-5);
    assert(actor.apply(1,0,TurnKind::commit,candidate).status==TurnStatus::ok);
    assert(actor.apply(1,0,TurnKind::commit,candidate).version==1);
    assert(actor.apply(1,0,TurnKind::commit,6).status==TurnStatus::id_reuse);
    assert(actor.apply(2,0,TurnKind::undo,1).status==TurnStatus::conflict);
    assert(actor.value()==candidate && actor.version()==1);
    assert(actor.apply(2,1,TurnKind::undo,1).value==7);
    assert(actor.apply(2,1,TurnKind::undo,1).version==2);
    assert(actor.value()==7 && actor.version()==2);
    assert(actor.apply(3,2,TurnKind::redo,1).value==candidate);
    assert(actor.apply(4,3,TurnKind::undo,1).status==TurnStatus::ok);
    assert(actor.apply(5,4,TurnKind::redo,1).status==TurnStatus::quota);
    assert(actor.value()==7 && actor.version()==4);
    inverse(state);
    assert(state[0]==7 && state[1]==2 && state[2]==3 && state[3]==1);
}
