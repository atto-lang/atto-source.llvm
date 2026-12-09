// Standalone reference, not compiler/runtime implementation.
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
using U=std::uint64_t;
static std::optional<U> increment(U x,U cap){if(x>=cap)return {};return x+1;}
static std::optional<std::pair<U,U>> release(U i,U r){if(r>=i)return {};return std::pair<U,U>{r+1,i-r-1};}
static void require(bool ok){if(!ok)throw std::runtime_error("counter invariant");}
int main(){
 constexpr U max=std::numeric_limits<U>::max();
 constexpr std::array<U,13> b{0,1,2,(U{1}<<32)-1,U{1}<<32,(U{1}<<53)-1,U{1}<<53,(U{1}<<53)+1,(U{1}<<63)-1,U{1}<<63,max-2,max-1,max};
 unsigned count=0;
 for(U x:b)for(U cap:b){
  auto n=increment(x,cap);auto r=release(cap,x);
  if(x<cap){require(n&&*n==x+1&&*n>x&&*n<=cap);require(r&&r->first==x+1&&r->second==cap-x-1);}
  else require(!n&&!r);
  ++count;
 }
 require(max+U{1}==0);require(!increment(max,max));require(release(max,max-1)==std::pair<U,U>{max,0});
 std::cout<<"COUNTER_NATIVE_PASS issues="<<count<<" releases="<<count<<" controls=3 HOST_REFERENCE_ONLY\n";
}
