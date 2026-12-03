#include "src/main/cpp/oreslang/runtime/ActorCheckedFrameBudget.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
using Budget = oreslang::ActorCheckedFrameBudget;
static void require(bool ok) { if (!ok) std::abort(); }
int main() {
    std::uint64_t cases=0, admitted=0, denied=0;
    for (std::size_t cap=1; cap<=16; ++cap)
      for (std::uint32_t depth=1; depth<=3; ++depth)
        for (std::size_t a=1; a<=cap; ++a)
          for (std::size_t b=1; b<=17; ++b) {
            Budget budget(cap,depth);
            auto first=budget.enter_frame(a);
            require(budget.used_bytes()==a && budget.active_frames()==1);
            const bool expect=depth>=2 && b<=cap-a;
            bool accepted=false;
            try {
              auto second=budget.enter_frame(b);
              accepted=true;
              require(expect && budget.used_bytes()==a+b && budget.active_frames()==2);
              budget.leave_frame(second);
              require(budget.used_bytes()==a && budget.active_frames()==1);
            } catch(const Budget::Overflow& e) {
              require(!expect && budget.terminal_overflow().has_value());
              require(e.limit()==(depth<2?oreslang::ActorFrameOverflowLimit::FrameCount:oreslang::ActorFrameOverflowLimit::ByteCapacity));
              require(budget.used_bytes()==a && budget.active_frames()==1);
            }
            require(accepted==expect);
            budget.leave_frame(first);
            require(budget.used_bytes()==0 && budget.active_frames()==0);
            require(budget.terminal_overflow().has_value()==!expect);
            ++cases; if(accepted) ++admitted; else ++denied;
          }
    std::printf("CHECKED_FRAME_PARITY_PASS cases=%llu admitted=%llu denied=%llu\n",
        static_cast<unsigned long long>(cases), static_cast<unsigned long long>(admitted),
        static_cast<unsigned long long>(denied));
}
