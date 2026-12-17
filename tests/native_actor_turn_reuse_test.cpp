#include "oreslang/runtime/NativeActorTurnCredits.hpp"
#include <atomic>
#include <array>
#include <optional>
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
  // A real split-acquisition/retire race: retain all successful credits
  // until join, so an observed quiescence cannot be rescued by early release.
  unsigned races = 0;
  for (std::size_t cap = 1; cap <= 3; ++cap) {
    for (unsigned round = 0; round < 128; ++round) {
      Gate gate(cap);
      std::array<std::optional<Gate::Claim>, 3> issued{};
      std::barrier start(4);
      std::array<std::thread, 3> callers;
      for (std::size_t i = 0; i < callers.size(); ++i) {
        callers[i] = std::thread([&, i] {
          start.arrive_and_wait();
          issued[i] = gate.try_acquire();
        });
      }
      start.arrive_and_wait();
      gate.retire();
      const bool observed_quiescent = gate.quiescent();
      require(!gate.try_acquire());
      for (auto& caller : callers) caller.join();
      std::size_t count = 0;
      for (const auto& credit : issued) count += credit.has_value();
      require(count <= cap && gate.in_flight() == count);
      require(!observed_quiescent || count == 0);
      require(gate.quiescent() == (count == 0));
      for (auto credit : issued) if (credit) require(gate.release(*credit));
      require(gate.quiescent() && !gate.try_acquire());
      ++races;
    }
  }
  // Reconstruct a gate at exactly the same storage address. Old domain
  // capabilities must not authorize its identically numbered first ticket.
  std::optional<Gate> recycled(std::in_place, 1);
  const Gate* address = &*recycled;
  const auto old = recycled->try_acquire();
  require(old && recycled->release(*old));
  recycled->retire(); require(recycled->quiescent());
  recycled.reset(); recycled.emplace(1);
  require(&*recycled == address);
  const auto fresh = recycled->try_acquire();
  require(fresh && !recycled->release(*old) && recycled->in_flight() == 1);
  require(recycled->release(*fresh));
  recycled->retire(); require(recycled->quiescent());
  require(races == 384);
  std::cout << "LLVM_TURN_RETIRE_RACE_PASS HOST_ONLY histories=" << races << '\n';
  require(histories == 384);
  std::cout << "LLVM_TURN_REUSE_PASS HOST_ONLY histories=" << histories << '\n';
}
