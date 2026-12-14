#include "ContinuationBackingV1.hpp"
#include <algorithm>
#include <barrier>
#include <coroutine>
#include <iostream>
#include <thread>
#include <unordered_map>
using L=atto_multi_pool_v1::Ledger<2,2>;
void need(bool b){if(!b)std::abort();}
struct Backing{
 L& ledger;std::mutex gate;std::unordered_map<void*,std::size_t> live;unsigned frees=0;
 void* allocate(std::size_t n) noexcept{
  std::lock_guard lock(gate);auto p=std::malloc(n);need(p!=nullptr);
  live.emplace(p,n);std::memset(p,0xa5,n);return p;
 }
 void release(void* p) noexcept{
  std::lock_guard lock(gate);auto i=live.find(p);need(i!=live.end());
  auto bytes=static_cast<unsigned char*>(p);
  need(std::all_of(bytes,bytes+i->second,[](auto x){return x==0;}));
  auto used=ledger.used();need(used[0]+used[1]>=i->second);
  live.erase(i);++frees;std::free(p);
 }
};
using Owner=atto_multi_pool_v1::ContinuationBacking<2,2,Backing>;
struct Task{
 struct promise_type{
  Task get_return_object(){return Task{std::coroutine_handle<promise_type>::from_promise(*this)};}
  std::suspend_never initial_suspend(){return {};}
  std::suspend_always final_suspend() noexcept{return {};}
  void return_void(){}
  void unhandled_exception(){std::terminate();}
 };
 std::coroutine_handle<promise_type> h;
 Task(const Task&)=delete;
 explicit Task(std::coroutine_handle<promise_type> x):h(x){}
 ~Task(){cancel();}
 void cancel(){if(h){h.destroy();h={};}}
};
Task paused(Owner::ExecutionLease e){
 need(e.read(0,0)==0&&e.write(0,0,42)&&e.write(0,15,91));
 need(!e.write(0,16,1));co_await std::suspend_always{};
 need(e.read(0,0)==42);co_return;
}
int main(){
 L l({16,8});Backing backing{l,{}, {},0};
 for(int n=0;n<256;++n){
  Owner a(l,backing,{16,std::nullopt}),b(l,backing,{std::nullopt,8});
  auto e=a.try_execute();need(e.has_value());auto f=paused(std::move(*e));need(!f.h.done());
  need(a.stop()&&!a.retired()&&!a.try_read()&&!a.try_execute()&&!a.stop());
  need(l.used()==L::Counts{16,8});
  {Owner denied(l,backing,{1,std::nullopt});need(denied.retired());}
  need(b.stop()&&b.retired()&&l.used()==L::Counts{16,0});
  {Owner peer(l,backing,{std::nullopt,8});need(peer.stop());}
  if(n%2){f.h.resume();need(f.h.done());}
  f.cancel();need(a.retired()&&l.used()==L::Counts{0,0});
  Owner c(l,backing,{16,8});
  {auto w=c.try_execute();need(w&&w->read(0,0)==0&&w->write(0,0,23));}
  auto r=c.try_read(),s=c.try_read();need(r&&s);
  std::barrier sync(2);
  std::thread worker([&]{need(r->read(0,0)==23);sync.arrive_and_wait();sync.arrive_and_wait();need(r->close());});
  sync.arrive_and_wait();need(!c.try_execute()&&c.stop()&&!c.retired()&&!c.try_read());
  sync.arrive_and_wait();worker.join();need(l.used()==L::Counts{16,8}&&s->read(0,0)==23);
  need(s->close()&&!s->close()&&!s->read(0,0)&&c.retired()&&l.used()==L::Counts{0,0});
  // Owner destruction seals admission but must not free a surviving lease.
  std::optional<Owner::ReadLease> surviving;
  {Owner d(l,backing,{16,std::nullopt});auto z=d.try_read();need(z.has_value());surviving.emplace(std::move(*z));}
  need(l.used()==L::Counts{16,0}&&surviving->read(0,0)==0);
  surviving.reset();need(l.used()==L::Counts{0,0});
 }
 need(backing.live.empty()&&backing.frees==1536);
 std::cout<<"CPP_CONTINUATION_BACKING_PASS histories=256 cancelled=128 resumed=128 borrow_pairs=256 owner_drop=256 frees=1536\n";
}
