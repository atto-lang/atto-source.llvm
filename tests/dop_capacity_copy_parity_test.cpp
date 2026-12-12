#include "oreslang/runtime/DopLayout.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

using oreslang::dop::Layout;
using oreslang::dop::Plan;
void check(bool condition) {
    if (!condition) throw std::runtime_error("capacity-copy geometry mismatch");
}

int main() {
    struct Shape { Layout layout; std::uint32_t lanes; };
    const std::array<Shape, 7> layouts{{{Layout::AoS, 1}, {Layout::SoA, 1},
        {Layout::AoSoA, 1}, {Layout::AoSoA, 2}, {Layout::AoSoA, 4},
        {Layout::AoSoA, 8}, {Layout::AoSoA, 16}}};
    std::uint64_t shapes = 0, cells = 0, next = 0, short_allocations = 0;
    for (const auto shape : layouts) for (std::uint32_t fields = 1; fields <= 8; ++fields) {
        for (std::uint64_t capacity = 0; capacity <= 32; ++capacity) {
            const Plan plan(shape.layout, capacity, fields, 8, 8, shape.lanes);
            // Independent sequential enumeration, not the planner's offset formula.
            std::vector<std::uint64_t> oracle(capacity * fields);
            std::uint64_t cursor = 0;
            auto visit = [&](std::uint64_t row, std::uint32_t field) {
                if (row < capacity) oracle.at(row * fields + field) = cursor;
                ++cursor;
            };
            if (shape.layout == Layout::AoS) {
                for (std::uint64_t r = 0; r < capacity; ++r)
                    for (std::uint32_t f = 0; f < fields; ++f) visit(r, f);
            } else if (shape.layout == Layout::SoA) {
                for (std::uint32_t f = 0; f < fields; ++f)
                    for (std::uint64_t r = 0; r < capacity; ++r) visit(r, f);
            } else {
                for (std::uint64_t r = 0; r < capacity; r += shape.lanes)
                    for (std::uint32_t f = 0; f < fields; ++f)
                        for (std::uint32_t lane = 0; lane < shape.lanes; ++lane) visit(r + lane, f);
            }
            check(plan.byte_length() == cursor * 8);
            for (std::uint64_t initialized = 0; initialized <= capacity; ++initialized) {
                std::vector<std::uint64_t> words(cursor, 0);
                for (std::uint64_t r = 0; r < initialized; ++r)
                    for (std::uint32_t f = 0; f < fields; ++f) {
                        const auto word = oracle.at(r * fields + f);
                        check(plan.byte_offset(r, f) == word * 8);
                        check(words.at(word) == 0);
                        words.at(word) = r * fields + f + 1;
                        ++cells;
                    }
                const auto copy = words; // test backing geometry, not an owner-copy API
                check(copy.size() * 8 == plan.byte_length());
                if (initialized < capacity) for (std::uint32_t f = 0; f < fields; ++f) {
                    const auto word = oracle.at(initialized * fields + f);
                    check(plan.byte_offset(initialized, f) == word * 8);
                    check(copy.at(word) == 0);
                    ++next;
                }
                const Plan short_plan(shape.layout, initialized, fields, 8, 8, shape.lanes);
                if (short_plan.byte_length() != plan.byte_length()) ++short_allocations;
                ++shapes;
            }
        }
    }
    check(shapes == 31416 && cells == 1507968 && next == 133056 && short_allocations == 26240);
    std::cout << "shapes=" << shapes << " cells=" << cells << " next=" << next
              << " short_allocations=" << short_allocations << '\n';
}
