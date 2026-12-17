#include "oreslang/runtime/TrustedActorBufferMailbox.hpp"
#include <atomic>
#include <iostream>
#include <thread>
using namespace oreslang::runtime;
using Box=TrustedActorBufferMailbox;
void check(bool v){if(!v)throw std::logic_error("ownership conservation");}
int main(){
 const TrustedBufferActor a{1,1},b{2,1},c{3,1};
 auto p=std::make_shared<TrustedActorBufferPool>(1,1024,8);
 for(unsigned i=0;i<256;++i){
  Box m(p,b,1);
  auto x=p->allocate(a,7),y=p->allocate(c,15);
  p->write(x,a,0,41);p->write(y,c,0,73);
  std::atomic<bool> go{false};bool ax=false,ay=false;
  std::thread u([&]{while(!go.load())std::this_thread::yield();try{m.send(x,a);ax=true;}catch(const std::logic_error& e){if(std::string(e.what())!="buffer mailbox full")throw;}});
  std::thread v([&]{while(!go.load())std::this_thread::yield();try{m.send(y,c);ay=true;}catch(const std::logic_error& e){if(std::string(e.what())!="buffer mailbox full")throw;}});
  go=true;u.join();v.join();
  check(ax!=ay&&m.pending()==1&&p->used_bytes()==22);
  // The losing producer still owns its original allocation and may release it.
  if(ax){check(p->read(y,c,0)==73);p->drop(y,c);}else{check(p->read(x,a,0)==41);p->drop(x,a);}
  m.close_graceful();auto delivered=m.receive(b);
  check(p->read(delivered,b,0)==(ax?41:73));
  check(p->used_bytes()==(ax?7:15));p->drop(delivered,b);
  check(p->used_bytes()==0&&m.abort()==0);
 }
 for(unsigned i=0;i<256;++i){
  Box m(p,b,1);auto x=p->allocate(a,15);p->write(x,a,0,93);
  std::atomic<bool> go{false};bool accepted=false;std::size_t discarded=0;
  std::thread u([&]{while(!go.load())std::this_thread::yield();try{m.send(x,a);accepted=true;}catch(const std::logic_error& e){if(std::string(e.what())!="buffer mailbox closed")throw;}});
  std::thread v([&]{while(!go.load())std::this_thread::yield();discarded=m.abort();});
  go=true;u.join();v.join();
  check(discarded==static_cast<std::size_t>(accepted)&&m.pending()==0);
  if(!accepted){check(p->used_bytes()==15&&p->read(x,a,0)==93);p->drop(x,a);}
  check(p->used_bytes()==0&&m.abort()==0);
 }
 // Destruction releases committed unread ownership but not unrelated sender bytes.
 for(unsigned i=0;i<256;++i){
  auto x=p->allocate(a,7),unrelated=p->allocate(c,11);
  {Box m(p,b,1);m.send(x,a);m.close_graceful();check(p->used_bytes()==18);}
  check(p->used_bytes()==11);p->drop(unrelated,c);check(p->used_bytes()==0);
 }
 std::cout<<"LLVM_OWNERSHIP_CONSERVATION_PASS|send_races=256|abort_races=256|destruction=256|guest=no\n";
}
