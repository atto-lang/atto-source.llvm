#include "oreslang/types/InvertedPhysicalOwnerV1.hpp"
#include <atomic>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
namespace {
using O=oreslang::dop::mir::InvertedPhysicalOwnerV1;
using K=oreslang::dop::mir::InvertedOwnerAccessKindV1;
using L=oreslang::dop::physical_v1::LayoutKind;
void check(bool b,const char*m){if(!b)throw std::runtime_error(m);}
oreslang::dop::mir::hir::Layout layout(){
 oreslang::InvertedStructDecl d;d.name="Particle";
 d.fields={{"id",oreslang::InvertedScalarKind::I64,true,0}};
 return oreslang::dop::mir::hir::Layout::from_decl(d);
}
template<class F>void closed(F f){try{f();}catch(const std::logic_error&){return;}throw std::runtime_error("closed operation admitted");}
}
int main(){
 for(unsigned round=0;round<256;++round){
  O owner(layout(),1,L::aos);owner.append_zeroed_row();
  const auto id=owner.owner_id();
  {auto writer=owner.issue(0,"id",K::Write);std::uint64_t v=round+100;std::memcpy(writer.write_cell(),&v,8);}
  auto pin=owner.issue(0,"id",K::Read);
  std::atomic<unsigned> ready{0}, finished{0};std::atomic<bool> go{false},done{false};
  std::vector<std::thread> workers;
  for(unsigned i=0;i<8;++i)workers.emplace_back([&]{
   ready.fetch_add(1,std::memory_order_release);
   while(!go.load(std::memory_order_acquire))std::this_thread::yield();
   for(unsigned j=0;j<64;++j){
    auto observed=owner.owner_id();check(observed==0||observed==id,"owner id corrupt");
    try{
     auto lease=owner.issue(0,"id",K::Read);std::uint64_t got=0;
     std::memcpy(&got,lease.read_cell(),8);check(got==round+100,"pinned read corrupt");
    }catch(const std::logic_error&){}
   }
   while(!done.load(std::memory_order_acquire))std::this_thread::yield();
   closed([&]{(void)owner.issue(0,"id",K::Read);});
   closed([&]{(void)owner.length();});
   check(owner.owner_id()==0,"closed id nonzero");
   finished.fetch_add(1,std::memory_order_release);
  });
  while(ready.load(std::memory_order_acquire)!=8)std::this_thread::yield();
  go.store(true,std::memory_order_release);
  owner.close();owner.close();done.store(true,std::memory_order_release);
  std::uint64_t got=0;std::memcpy(&got,pin.read_cell(),8);check(got==round+100,"close invalidated admitted lease");
  pin.release();
  for(auto& w:workers)w.join();
  check(finished.load()==8,"worker missing");
 }
 // Closed owner with no leases must deny every new admission.
 O empty(layout(),1,L::aos);empty.close();closed([&]{(void)empty.append_zeroed_row();});
 std::cout<<"INVERTED_OWNER_CLOSE_PASS rounds=256 workers=2048 attempts=131072\n";
}
