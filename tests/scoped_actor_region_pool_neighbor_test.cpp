// HOST_ONLY: single-scheduler pool lifecycle; manually scrubbed slots.
// This is not a compiled Atto guest or proof of physical heap retirement.
#include "oreslang/runtime/ActorSlabHeap.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
int main(){
#if defined(ORES_SLAB_HEAP_HAS_MMAP)
 unsigned cases=0;
 using Pool=oreslang::runtime::BasicActorHeapRegionPool<1024>;
 Pool p(4,1024,true), q(4,1024,true), legacy(4,1024);
 assert(p.ok()&&q.ok()&&legacy.ok());
 assert(!p.acquire()&&!legacy.acquire_scoped());
 for(unsigned i=0;i<100000;i++){
  auto a=p.acquire_scoped(), b=p.acquire_scoped();
  assert(a&&b&&p.available()==2);
  auto* x=static_cast<unsigned char*>(p.resolve_scoped(a));
  auto* y=static_cast<unsigned char*>(p.resolve_scoped(b));
  assert(x&&y&&x!=y);
  std::memset(x,0x5a,1024);std::memset(y,0x7b,1024);
  assert(!q.resolve_scoped(a)&&!q.release_scoped(a));
  assert(!legacy.resolve_scoped(a)&&!p.release(x));
  std::memset(x,0,1024);
  assert(p.release_scoped(a)&&!p.resolve_scoped(a)&&!p.release_scoped(a));
  auto c=p.acquire_scoped();assert(c&&p.resolve_scoped(c)==x);
  assert(!p.resolve_scoped(a)&&!p.release_scoped(a));
  for(unsigned j=0;j<1024;j++)assert(x[j]==0&&y[j]==0x7b);
  std::memset(y,0,1024);
  assert(p.release_scoped(b)&&p.release_scoped(c)&&p.available()==4);
  cases++;
 }
 std::printf("PASS scoped pool neighbor lifecycle cases=%u\n",cases);
 return 0;
#else
 std::fputs("NOT_EXECUTED: mmap unavailable\n",stderr);
 return 77;
#endif
}
