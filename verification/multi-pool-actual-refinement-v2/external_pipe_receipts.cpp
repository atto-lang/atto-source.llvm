// Native physical I/O receipt, not a guest scheduler integration.
#include "NativeSelectContinuationFence.hpp"
#include "MultiPoolScopedAllocationV1.hpp"
#include <array>
#include <latch>
#include <thread>
#include <cstdlib>
#include <iostream>
#include <unistd.h>
#include <poll.h>
using Ledger=atto_multi_pool_v1::Ledger<2,3>;
using Fence=oreslang::runtime::NativeSelectContinuationFence<3>;
constexpr Ledger::Counts FULL{4,3};
void require(bool b,const char* why){if(!b){std::cerr<<why<<'\n';std::abort();}}
void charged(Ledger& l){require(l.used()==FULL,"charge");require(!l.reserve({1,std::nullopt})&&!l.reserve({std::nullopt,1}),"premature admission");}
struct Backing{
 Ledger& l; Fence& f; unsigned frees=0;
 void* allocate(std::size_t n) noexcept{charged(l);return std::malloc(n);}
 void release(void* p) noexcept{require(f.retirement_ready(),"free before terminal receipts");charged(l);std::free(p);++frees;charged(l);}
};
using Scope=atto_multi_pool_v1::ScopedAllocation<2,3,Backing>;
void run(unsigned first,bool eof){
 Ledger l(FULL);Fence f;Backing b{l,f};
 {
  Scope scope(l,b,{4,3});require(scope.valid(),"scope");
  std::array<std::array<int,2>,2> pipes{};
  for(auto& p:pipes)require(pipe(p.data())==0,"pipe");
  auto queued=f.register_continuation(1);
  auto a=f.try_retain_external(1),c=f.try_retain_external(1);
  require(a.valid()&&c.valid()&&f.executing()==2,"pin before start");
  require(!f.try_retain_external(2).valid()&&!f.try_retain_external(1).valid(),"stale/capacity");
  require(f.try_advance(1)==Fence::AdvanceStatus::execution_retained,"advance");
  std::latch entered(2);
  auto read=[&](unsigned i,Fence::Execution lease){
    auto* p=static_cast<unsigned char*>(scope.data(i));
    entered.count_down();
    pollfd fd{pipes[i][0],POLLIN,0};
    require(poll(&fd,1,5000)>0,"physical read timeout");
    auto n=::read(pipes[i][0],p,1);
    require(n==(eof&&i==first?0:1),"terminal read result");
    if(n==1)require(p[0]==42+i,"read backing");
    require(::close(pipes[i][0])==0,"reader close");
    require(lease.close()&&!lease.close(),"single terminal retirement");
  };
  std::thread w0(read,0,std::move(a)),w1(read,1,std::move(c));
  std::array<std::thread*,2> threads{&w0,&w1};
  entered.wait();require(!a.valid()&&!c.valid(),"move invalidates original");
  require(f.close()&&!queued.active()&&!f.retirement_ready(),"STOP retains I/O");
  require(!f.try_retain_external(1).valid(),"post STOP");
  charged(l);
  auto settle=[&](unsigned i){unsigned char v=static_cast<unsigned char>(42+i);
    if(!(eof&&i==first))require(::write(pipes[i][1],&v,1)==1,"write");
    require(::close(pipes[i][1])==0,"writer close");threads[i]->join();
  };
  settle(first);require(f.executing()==1&&!f.retirement_ready(),"peer still pending");charged(l);
  settle(1-first);require(f.retirement_ready()&&f.executing()==0&&b.frees==0,"logical terminal");charged(l);
 }
 require(l.used()==Ledger::Counts{0,0}&&b.frees==2,"physical refund");
 auto peer=l.reserve({4,3});require(peer&&l.acknowledge_reclaim(*peer),"readmission");
}
int main(){
 unsigned cases=0;for(unsigned n=0;n<32;++n)for(unsigned first=0;first<2;++first)for(bool eof:{false,true}){run(first,eof);++cases;}
 require(cases==128,"census");std::cout<<"NATIVE_EXTERNAL_PIPE_PASS cases=128 receipts=256 frees=256\n";
}
