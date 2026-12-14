#include "oreslang/runtime/NativeActorTurnCredits.hpp"
#include <atomic>
#include <barrier>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>
using Gate = oreslang::runtime::NativeActorTurnCredits;
static void require(bool ok) { if (!ok) std::abort(); }
int main() {
  unsigned histories = 0;
  for (std::size_t cap = 1; cap <= 3; ++cap) {
    for (unsigned round = 0; round < 128; ++round) {
      Gate gate(cap), foreign(1);
      std::vector<Gate::Claim> previous, live;
      for (std::size_t i = 0; i < cap; ++i) {
        auto claim = gate.try_acquire(); require(claim.has_value());
        previous.push_back(*claim);
      }
      for (auto claim : previous) require(gate.release(claim));
      for (std::size_t i = 0; i < cap; ++i) {
        auto claim = gate.try_acquire(); require(claim.has_value());
        live.push_back(*claim);
      }
      auto outsider = foreign.try_acquire(); require(outsider.has_value());
      std::barrier start(3);
      std::thread stale([&] {
        start.arrive_and_wait();
        for (auto claim : previous) require(!gate.release(claim));
        require(!gate.release(*outsider));
      });
      std::thread stop([&] { start.arrive_and_wait(); gate.retire(); });
      start.arrive_and_wait();
      stale.join(); stop.join();
      require(gate.in_flight() == cap && !gate.quiescent() && !gate.try_acquire());
      for (std::size_t i = 0; i < cap; ++i) {
        std::atomic<unsigned> wins{0};
        std::barrier release(2);
        std::thread duplicate([&] { release.arrive_and_wait(); if (gate.release(live[i])) ++wins; });
        release.arrive_and_wait(); if (gate.release(live[i])) ++wins;
        duplicate.join();
        require(wins == 1 && gate.in_flight() == cap - i - 1);
        require(gate.quiescent() == (i + 1 == cap));
      }
      require(foreign.release(*outsider));
      foreign.retire(); require(foreign.quiescent());
      ++histories;
    }
  }
  require(histories == 384);
  std::cout << "LLVM_TURN_REUSE_PASS HOST_ONLY histories=" << histories << '\n';
}
