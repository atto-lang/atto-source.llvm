// Actual native ActorSlabHeap32 versus inline cells. Host runtime differential,
// not Atto guest lowering; trusted test-owned live allocations only.
#include "oreslang/runtime/ActorSlabHeap32.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <new>
#include <vector>
using oreslang::runtime::vm::ActorSlabHeap32;
static std::size_t allocations=0;
void* operator new(std::size_t n){++allocations;if(auto*p=std::malloc(n?n:1))return p;throw std::bad_alloc();}
void operator delete(void*p)noexcept{std::free(p);}
void operator delete(void*p,std::size_t)noexcept{std::free(p);}
static std::size_t checks=0,cases=0;
static void yes(bool b){++checks;if(!b){std::cerr<<"FAIL "<<checks<<"\n";std::abort();}}
static bool span(std::uint32_t start,std::uint32_t len,std::int64_t i,std::uint64_t cap,std::uint32_t& out){
    // The actual native bind contract is stricter than abstract end <= 2^32.
    if(cap>UINT32_MAX||start==0||start%8!=0||start>=cap||len==0)return false;
    const auto size=std::uint64_t{len}*8;
    if(size>cap-start||i<0||static_cast<std::uint64_t>(i)>=len)return false;
    const auto off=std::uint64_t{start}+static_cast<std::uint64_t>(i)*8;
    if(off+8>cap||off>UINT32_MAX)return false;
    out=static_cast<std::uint32_t>(off);return true;
}
static void put(std::uint8_t* cage,std::uint32_t off,std::int64_t v){std::memcpy(cage+off,&v,8);}
static std::int64_t get(const std::uint8_t* cage,std::uint32_t off){std::int64_t v;std::memcpy(&v,cage+off,8);return v;}
template<std::size_t N> static void differential(ActorSlabHeap32& heap,std::uint8_t* cage,std::uint64_t cap){
    const auto before=allocations;
    const auto left=heap.allocate(8,8),cells=heap.allocate(N*8,8),right=heap.allocate(8,8);
    yes(left&&cells&&right&&left!=cells&&right!=cells&&left!=right);
    std::array<std::int64_t,N> local{},oracle{};
    put(cage,left,123);put(cage,right,-123);
    for(std::size_t i=0;i<N;++i){local[i]=oracle[i]=static_cast<std::int64_t>(i)*17-32;put(cage,cells+static_cast<std::uint32_t>(i*8),local[i]);}
    const auto check=[&](std::int64_t index){
        for(auto v:std::array<std::int64_t,5>{INT64_MIN,-1,0,42,INT64_MAX}){
            const bool valid=index>=0&&static_cast<std::uint64_t>(index)<N;
            std::uint32_t off=0;
            yes(span(cells,N,index,cap,off)==valid);
            if(valid){const auto k=static_cast<std::size_t>(index);local[k]=v;put(cage,off,v);oracle[k]=v;yes(get(cage,off)==local[k]);}
            else{yes(off==0);}
            for(std::size_t j=0;j<N;++j){yes(local[j]==oracle[j]);yes(get(cage,cells+static_cast<std::uint32_t>(j*8))==oracle[j]);}
            yes(get(cage,left)==123&&get(cage,right)==-123);
            ++cases;
        }
    };
    for(std::int64_t i=-20;i<=20;++i)check(i);
    for(auto i:std::array<std::int64_t,5>{INT64_MIN,-4294967296LL,2147483648LL,4294967296LL,INT64_MAX})check(i);
    yes(heap.release(cells,N*8,8));
    for(std::size_t j=0;j<N;++j)yes(get(cage,cells+static_cast<std::uint32_t>(j*8))==0);
    yes(get(cage,left)==123&&get(cage,right)==-123);
    yes(heap.release(left,8,8)&&heap.release(right,8,8));
    yes(allocations==before);
}
int main(){
    std::vector<std::uint8_t> memory(65536,0);
    ActorSlabHeap32 heap(32768);heap.bind(memory.data(),4096);
    differential<1>(heap,memory.data(),36864);
    differential<2>(heap,memory.data(),36864);
    differential<3>(heap,memory.data(),36864);
    differential<8>(heap,memory.data(),36864);
    differential<16>(heap,memory.data(),36864);
    yes(cases==1150);
    std::uint32_t off=0;
    yes(!span(8,1,0,UINT64_C(4294967296),off));
    yes(span(UINT32_MAX-15,1,0,UINT32_MAX,off)&&off==UINT32_MAX-15);
    // Exhaustion and scrubbing in real bounded memory, not simulated addresses.
    const auto before=allocations;
    const auto full=heap.allocate(32768,8);yes(full==4096);
    put(memory.data(),full,99);yes(heap.allocate(8,8)==0);yes(get(memory.data(),full)==99);
    yes(heap.release(full,32768,8));yes(get(memory.data(),full)==0);yes(allocations==before);
    std::cout<<"NATIVE_HEAP32_INLINE_DIFFERENTIAL_PASS cases="<<cases<<" checks="<<checks<<" host_new_hot_path=0 guest_refinement=false\n";
}
