// Test-only trusted carrier for the bounded sequence guest. Raw offsets never
// leave this carrier; only live, fixed-extent storage is lent synchronously.
#include "oreslang/runtime/ActorSlabHeap32.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <cstdio>
#include <new>
using oreslang::runtime::vm::ActorSlabHeap32;
alignas(8) static std::array<std::uint8_t,65536> cage{};
static ActorSlabHeap32 heap(32768);
static std::uint32_t active=0, extent=0;
static std::size_t news=0;
void* operator new(std::size_t n){++news;if(auto*p=std::malloc(n?n:1))return p;throw std::bad_alloc();}
void operator delete(void*p)noexcept{std::free(p);}
void operator delete(void*p,std::size_t)noexcept{std::free(p);}
extern "C" void* atto_sequence_heap32_acquire(std::uint64_t bytes){
 if(active||bytes==0||bytes>128||bytes%8)std::abort();
 const auto off=heap.allocate(static_cast<std::uint32_t>(bytes),8);
 if(!off)return nullptr;
 if(off<4096||std::uint64_t{off}+bytes>36864)std::abort();
 active=off;extent=static_cast<std::uint32_t>(bytes);
 return cage.data()+off;
}
extern "C" void atto_sequence_heap32_release(void* p){
 if(!active||p!=cage.data()+active)std::abort();
 const auto off=active, n=extent;
 if(!heap.release(off,n,8))std::abort();
 for(std::uint32_t j=0;j<n;++j)if(cage[off+j]!=0)std::abort();
 active=extent=0;
}
extern "C" int atto_sequence_run(std::int64_t);
int main(int argc,char**argv){
 if(argc!=2&&argc!=3)return 99;
 if(argc==3&&std::strcmp(argv[2],"exhausted")!=0)return 99;
 char*end=nullptr;errno=0;const auto i=std::strtoll(argv[1],&end,10);
 if(errno||end==argv[1]||*end)return 99;
 heap.bind(cage.data(),4096);
 if(argc==3){
  const auto full=heap.allocate(32768,8);if(full!=4096)std::abort();
  cage[full]=0x5a;const auto before=news;
  const auto status=atto_sequence_run(static_cast<std::int64_t>(i));
  if(active||extent||cage[full]!=0x5a||news!=before||status!=12)std::abort();
  if(!heap.release(full,32768,8))std::abort();
  return status;
 }
 // Pre-admitted sidecar, unrelated live sentinel allocations.
 const auto left=heap.allocate(8,8),right=heap.allocate(8,8);
 if(!left||!right||left==right)std::abort();
 cage[left]=0xa5;cage[right]=0x5a;
 const auto before=news;
 const auto status=atto_sequence_run(static_cast<std::int64_t>(i));
 if(active||extent||cage[left]!=0xa5||cage[right]!=0x5a||news!=before)std::abort();
 if(!heap.release(left,8,8)||!heap.release(right,8,8))std::abort();
 return status;
}
