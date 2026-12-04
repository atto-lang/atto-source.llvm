#include "oreslang/runtime/PinnedContinuationGate.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <vector>
using namespace oreslang::runtime;
using Gate=BorrowerPinnedContinuationGate;
using Loan=Gate::Loan;
using Terminal=AsyncIoTerminal;
constexpr AsyncIoTicket ticket{1,1,1};
void check(bool ok){if(!ok)throw std::runtime_error("continuation correspondence mismatch");}
struct State {int stage=0,terminal=0;std::array<int,3> slots{};auto operator<=>(const State&) const=default;};
struct Action {int kind,slot=0,owner=0,mode=0,terminal=0;};
using History=std::vector<Action>;
using Receipts=std::array<std::optional<Gate::Receipt>,3>;
int live(const State&s){int n=0;for(int x:s.slots)n+=x!=0;return n;}
int exclusive(const State&s){int n=0;for(int x:s.slots)n+=x==2||x==4;return n;}
std::pair<State,bool> step(State s,Action a){
 State n=s;bool ok=false;
 switch(a.kind){
 case 0:ok=s.stage==0&&s.slots[a.slot]==0&&exclusive(s)==0&&(a.mode==0||live(s)==0);if(ok)n.slots[a.slot]=(a.owner-1)*2+a.mode+1;break;
 case 1:ok=s.slots[a.slot]!=0&&((s.slots[a.slot]-1)/2+1)==a.owner;if(ok)n.slots[a.slot]=0;break;
 case 2:ok=s.stage==0;if(ok){n.stage=1;n.terminal=a.terminal;}break;
 case 3:ok=s.stage==1;if(ok)n.stage=2;break;
 case 4:ok=s.stage==2;if(ok)n.stage=3;break;
 case 5:ok=s.stage==3;if(ok)n.stage=4;break;
 case 6:ok=s.stage==4&&live(s)==0;if(ok)n.stage=5;break;
 }
 check(exclusive(n)==0||(exclusive(n)==1&&live(n)==1));
 check((n.stage==0)==(n.terminal==0));check(n.stage!=5||live(n)==0);
 if(!ok||s.stage==5)check(n==s);
 return {n,ok};
}
std::vector<Action> actions(const State&s){
 std::vector<Action> a;
 for(int i=0;i<3;i++)if(!s.slots[i])for(int o=1;o<=2;o++)for(int m=0;m<=1;m++)a.push_back({0,i,o,m});
 for(int i=0;i<3;i++)for(int o=1;o<=2;o++)a.push_back({1,i,o});
 for(int t=1;t<=5;t++)a.push_back({2,0,0,0,t});
 for(int k=3;k<=6;k++)a.push_back({k});
 return a;
}
bool execute(Gate&g,Receipts&r,Action a){
 switch(a.kind){
 case 0:{auto x=g.acquire(ticket,a.owner,static_cast<Loan>(a.mode));if(x)r[a.slot]=x;return x.has_value();}
 case 1:return r[a.slot]&&g.release(ticket,a.owner,*r[a.slot]);
 case 2:return g.settle(ticket,static_cast<Terminal>(a.terminal));
 case 3:return g.broker_acknowledge(ticket);
 case 4:return g.try_claim_resume(ticket);
 case 5:return g.finish_resume(ticket);
 case 6:return g.try_retire(ticket);
 default:throw std::runtime_error("unknown action");
 }
}
void observe(const Gate&g,const State&s){
 check(static_cast<int>(g.terminal())==s.terminal);
 check(g.retired()==(s.stage==5));
 const auto want=s.stage==5?PinnedContinuationGate::retirement_fence_bit:exclusive(s)?PinnedContinuationGate::exclusive_bit:static_cast<std::uint32_t>(live(s));
 check(g.loan_state()==want);
}
int main(){
 std::vector<std::pair<State,History>> q{{State{},History{}}};
 std::set<State> seen{State{}};
 std::uint64_t edges=0,accepted=0,rejected=0,retired=0,boundary=0;
 for(std::size_t i=0;i<q.size();i++){
  const auto [s,h]=q[i];if(s.stage==5)++retired;
  for(Action a:actions(s)){
   Gate g(ticket);Receipts r{};State prev{};
   for(Action b:h){auto [n,ok]=step(prev,b);check(execute(g,r,b)==ok);observe(g,n);prev=n;}
   check(prev==s);auto [n,ok]=step(s,a);check(execute(g,r,a)==ok);observe(g,n);
   ++edges;if(ok)++accepted;else ++rejected;
   if(seen.insert(n).second){auto next=h;next.push_back(a);q.emplace_back(n,next);}
  }
 }
 for(int t=1;t<=5;t++){
  Gate g(ticket);std::vector<Gate::Receipt> r;
  for(unsigned i=0;i<64;i++){auto v=g.acquire(ticket,i+1,Loan::shared);check(v.has_value());r.push_back(*v);++boundary;}
  check(!g.acquire(ticket,65,Loan::shared));++boundary;check(!g.acquire(ticket,65,Loan::exclusive));++boundary;
  check(g.settle(ticket,static_cast<Terminal>(t)));++boundary;check(g.broker_acknowledge(ticket));++boundary;
  check(g.try_claim_resume(ticket));++boundary;check(g.finish_resume(ticket));++boundary;
  for(unsigned i=0;i<64;i++){check(!g.try_retire(ticket));++boundary;check(g.release(ticket,i+1,r[i]));++boundary;check(!g.release(ticket,i+1,r[i]));++boundary;}
  check(g.try_retire(ticket));++boundary;check(!g.try_retire(ticket));++boundary;check(g.loan_state()==PinnedContinuationGate::retirement_fence_bit);++boundary;
 }
 check(seen.size()==698&&edges==13806&&accepted==1985&&rejected==11821&&retired==5&&boundary==1325);
 std::cout<<"CONTINUATION_ORACLE_PASS states="<<seen.size()<<" edges="<<edges<<" accepted="<<accepted<<" rejected="<<rejected<<" retired="<<retired<<" capacity="<<boundary<<"\n";
}
