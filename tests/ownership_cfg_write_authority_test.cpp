#include "oreslang/types/OwnershipCfg.hpp"
#include <array>
#include <iostream>
#include <stdexcept>
using namespace oreslang::ownership;
using Kind = Operation::Kind;

static void require(bool ok) { if (!ok) throw std::runtime_error("write authority oracle disagreement"); }
static bool admit(const Operation& op, State initial) {
    const State before = initial;
    bool accepted = true;
    try { apply(op, initial); }
    catch (const std::runtime_error& ex) {
        require(std::string(ex.what()).find("ownership violation:") != std::string::npos);
        accepted = false;
    }
    // These operations authorize access only. They do not change ownership.
    require(initial == before);
    return accepted;
}
static bool graph_admit(const Graph& graph) {
    try { verify(graph); return true; }
    catch (const std::runtime_error& ex) {
        require(std::string(ex.what()).find("ownership violation:") != std::string::npos);
        return false;
    }
}
int main() {
    const std::array<std::string,2> names{"x","y"};
    unsigned states=0, positive=0, negative=0, stale=0;
    auto check = [&](const Operation& op, const State& state, bool expected) {
        require(admit(op,state)==expected);
        if(expected) ++positive; else ++negative;
    };
    // Exhaustively assign four distinct tokens: absent, shared x, exclusive x,
    // shared y, exclusive y. Independently count loan kinds for the oracle.
    for(unsigned code=0;code<625;++code) {
        unsigned n=code;
        std::array<unsigned,4> assignment{};
        std::array<unsigned,2> shared{},exclusive{};
        for(auto& a:assignment) {
            a=n%5; n/=5;
            if(a!=0) {
                const unsigned owner=(a-1)/2;
                if(a%2) ++shared[owner]; else ++exclusive[owner];
            }
        }
        if(exclusive[0]>1 || exclusive[1]>1 ||
           (exclusive[0]&&shared[0]) || (exclusive[1]&&shared[1])) continue;
        State state{{"x",PlaceState(kOwned)},{"y",PlaceState(kOwned)}};
        for(unsigned i=0;i<4;++i) {
            const unsigned a=assignment[i]; if(a==0) continue;
            auto& cell=state.at(names[(a-1)/2]);
            if(a%2) { ++cell.shared_loans; cell.shared_loan_ids.insert(i+1); }
            else { cell.exclusive_loan=true; cell.exclusive_loan_id=i+1; }
        }
        ++states;
        for(unsigned o=0;o<2;++o) {
            check({Kind::Read,names[o]},state,exclusive[o]==0);
            check({Kind::WriteOwned,names[o]},state,exclusive[o]==0&&shared[o]==0);
            for(unsigned id=0;id<=5;++id) {
                const unsigned a=id>=1&&id<=4?assignment[id-1]:0;
                check({Kind::UseSharedLoan,names[o],id},state,a==2*o+1);
                check({Kind::UseExclusiveLoan,names[o],id},state,a==2*o+2);
                if(a==2*o+2) {
                    State released=state;
                    apply({Kind::ReleaseExclusive,names[o],id},released);
                    check({Kind::UseExclusiveLoan,names[o],id},released,false);
                    ++stale;
                }
            }
            check({Kind::UseSharedLoan,names[o]},state,false);
            check({Kind::UseExclusiveLoan,names[o]},state,false);
            check({Kind::WriteOwned,names[o],1},state,false);
        }
    }
    require(states==157);
    for(const auto mask:{kUninitialized,kMoved,kDropped,static_cast<ValueMask>(kOwned|kMoved)}) {
        State state{{"x",PlaceState(mask)}};
        check({Kind::WriteOwned,"x"},state,false);
    }
    // Canonical C07, C08, C25, C55, H12, H16 graph shapes; Return is a
    // terminal block in this engine. These are host authorization witnesses,
    // not a claim that the source compiler emits a matching graph or store.
    Graph c07{{{"x",PlaceState(kUninitialized)}}, {{{{Kind::Initialize,"x"},{Kind::BorrowExclusive,"x",10},{Kind::UseExclusiveLoan,"x",10},{Kind::ReleaseExclusive,"x",10}}, {}}}};
    require(graph_admit(c07));
    Graph c08=c07; c08.blocks[0].operations={{Kind::Initialize,"x"},{Kind::BorrowShared,"x",10},{Kind::WriteOwned,"x"}};
    require(!graph_admit(c08));
    Graph c25=c07; c25.blocks[0].operations[1]={Kind::BorrowShared,"x",10}; c25.blocks[0].operations[3]={Kind::ReleaseShared,"x",10};
    require(!graph_admit(c25));
    Graph c55{{{"x",PlaceState(kUninitialized)}}, {{{{Kind::Initialize,"x"}},{1,2}},{{{Kind::Read,"x"}},{3}},{{{Kind::WriteOwned,"x"}},{3}},{{{Kind::Read,"x"}},{}}}};
    require(graph_admit(c55));
    Graph h12{{{"x",PlaceState(kUninitialized)}}, {{{{Kind::Initialize,"x"}},{1}},{{{Kind::BorrowExclusive,"x",10},{Kind::UseExclusiveLoan,"x",10},{Kind::ReleaseExclusive,"x",10}},{1,2}},{{},{}}}};
    require(graph_admit(h12));
    Graph h16=h12; h16.blocks[1].operations[0]={Kind::BorrowShared,"x",10}; h16.blocks[1].operations[2]={Kind::ReleaseShared,"x",10};
    require(!graph_admit(h16));
    std::cout<<"LLVM_CFG_WRITE_AUTHORITY_PASS states="<<states<<" accepted="<<positive<<" rejected="<<negative<<" stale="<<stale<<" canonical_graphs=6 HOST_ONLY\n";
}
