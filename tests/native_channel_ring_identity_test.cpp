#include "oreslang/runtime/NativeSelectableI64Channel.hpp"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>

static void require(bool condition) {
    if (!condition) std::abort();
}

template <std::size_t Capacity>
static unsigned run() {
    using Channel = oreslang::runtime::NativeSelectableI64Channel<Capacity, 4>;
    using Write = typename Channel::WriteStatus;
    using Read = typename Channel::ReadStatus;
    unsigned histories = 0;
    // Every possible close position after a wrapped full-buffer rotation.
    for (std::size_t close_after = 0; close_after <= 3 * Capacity; ++close_after) {
        Channel q;
        std::deque<std::int64_t> oracle;
        std::int64_t next = 0;
        for (std::size_t i = 0; i < Capacity; ++i) {
            require(q.try_write_result(next) == Write::Written);
            oracle.push_back(next++);
        }
        for (std::size_t i = 0; i < close_after; ++i) {
            require(q.try_write_result(-1) == Write::WouldBlock);
            auto out = q.try_read_result();
            require(out.status == Read::Value && out.value == oracle.front());
            oracle.pop_front();
            require(q.try_write_result(next) == Write::Written);
            oracle.push_back(next++);
            require(q.size() == oracle.size());
        }
        require(q.close());
        require(!q.close());
        require(q.try_write_result(-2) == Write::Closed);
        while (!oracle.empty()) {
            auto out = q.try_read_result();
            require(out.status == Read::Value && out.value == oracle.front());
            oracle.pop_front();
            require(q.size() == oracle.size());
        }
        require(q.try_read_result().status == Read::Eof);
        require(q.try_read_result().status == Read::Eof);
        ++histories;
    }
    return histories;
}

int main() {
    auto total = run<1>() + run<2>() + run<3>() + run<4>() + run<8>() + run<16>();
    require(total == 108);
    std::cout << "NATIVE_RING_IDENTITY_PASS histories=" << total << " capacities=6\n";
}
