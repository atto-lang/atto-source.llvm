#include "../src/main/cpp/oreslang/runtime/ActorCheckedFrameBudget.hpp"
#include <array>
#include <cassert>
#include <iostream>
#include <thread>
#include <algorithm>
int main() {
  using namespace oreslang;
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  for (unsigned remaining=0; remaining<=8; ++remaining) {
    MonotonicDomainV1 domain(max-1-remaining);
    for(unsigned i=0;i<remaining;++i) assert(domain.try_issue()==max-remaining+i);
    for(unsigned i=0;i<64;++i) assert(domain.try_issue()==0);
  }
  for(unsigned round=0;round<64;++round) {
    MonotonicDomainV1 domain(max-5);
    std::array<std::uint64_t,8> results{};
    std::array<std::thread,8> threads;
    for(unsigned i=0;i<8;++i) threads[i]=std::thread([&,i]{results[i]=domain.try_issue();});
    for(auto& t:threads)t.join();
    std::sort(results.begin(),results.end());
    for(unsigned i=0;i<4;++i)assert(results[i]==0);
    for(unsigned i=4;i<8;++i)assert(results[i]==max-8+i);
    assert(domain.try_issue()==0);
  }
  ActorCheckedFrameBudget a(8,2), b(8,2);
  auto x=a.enter_frame(4), y=a.enter_frame(4);
  try { a.leave_frame(x); assert(false); } catch(const std::logic_error&) {}
  try { b.leave_frame(y); assert(false); } catch(const std::logic_error&) {}
  assert(a.used_bytes()==8 && b.used_bytes()==0);
  a.leave_frame(y);a.leave_frame(x);
  try { a.leave_frame(x); assert(false); } catch(const std::logic_error&) {}
  assert(a.used_bytes()==0);
  std::cout<<"FRAME_DOMAIN_PASS boundary_states=9 contention_rounds=64 negative_tokens=3\n";
}
