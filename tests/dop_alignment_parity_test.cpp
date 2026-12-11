#include "oreslang/runtime/DopLayout.hpp"
#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

using oreslang::dop::Layout;
using oreslang::dop::Plan;
void check(bool condition) {
    if (!condition) throw std::runtime_error("aligned layout oracle mismatch");
}
int main() {
    struct Shape { Layout layout; std::uint32_t lanes; };
    const std::array<Shape, 7> layouts{{{Layout::AoS, 1}, {Layout::SoA, 1},
        {Layout::AoSoA, 1}, {Layout::AoSoA, 2}, {Layout::AoSoA, 4},
        {Layout::AoSoA, 8}, {Layout::AoSoA, 16}}};
    std::uint64_t shapes = 0, cells = 0, padding = 0, bounds = 0;
    for (const auto shape : layouts) for (std::uint32_t width : {1u, 2u, 4u, 8u}) {
        for (std::uint32_t align = width; align <= 64; align *= 2) {
            for (std::uint32_t fields = 1; fields <= 8; ++fields) {
                for (std::uint64_t rows = 0; rows <= 32; ++rows) {
                    const Plan plan(shape.layout, rows, fields, width, align, shape.lanes);
                    std::vector<std::uint64_t> offsets(rows * fields);
                    std::uint64_t cursor = 0;
                    auto pad = [&] { while (cursor % align) ++cursor; };
                    auto visit = [&](std::uint64_t r, std::uint32_t f) {
                        if (r < rows) offsets.at(r * fields + f) = cursor;
                        cursor += width;
                    };
                    if (shape.layout == Layout::AoS) {
                        for (std::uint64_t r = 0; r < rows; ++r) {
                            for (std::uint32_t f = 0; f < fields; ++f) visit(r, f);
                            pad();
                        }
                    } else if (shape.layout == Layout::SoA) {
                        for (std::uint32_t f = 0; f < fields; ++f) {
                            for (std::uint64_t r = 0; r < rows; ++r) visit(r, f);
                            pad();
                        }
                    } else {
                        for (std::uint64_t r = 0; r < rows; r += shape.lanes) {
                            for (std::uint32_t f = 0; f < fields; ++f)
                                for (std::uint32_t lane = 0; lane < shape.lanes; ++lane) visit(r + lane, f);
                            pad();
                        }
                    }
                    check(plan.byte_length() == cursor);
                    std::vector<bool> touched(cursor, false);
                    for (std::uint64_t r = 0; r < rows; ++r) for (std::uint32_t f = 0; f < fields; ++f) {
                        const auto offset = plan.byte_offset(r, f);
                        check(offset == offsets.at(r * fields + f));
                        check(offset % width == 0 && offset <= cursor && width <= cursor - offset);
                        for (std::uint32_t b = 0; b < width; ++b) {
                            check(!touched.at(offset + b));
                            touched.at(offset + b) = true;
                        }
                        ++cells;
                    }
                    for (bool live : touched) if (!live) ++padding;
                    for (const auto invalid : {std::array<std::uint64_t, 2>{rows, 0}, {0, fields}}) {
                        bool rejected = false;
                        try { (void)plan.byte_offset(invalid[0], static_cast<std::uint32_t>(invalid[1])); }
                        catch (const std::out_of_range&) { rejected = true; }
                        check(rejected); ++bounds;
                    }
                    ++shapes;
                }
            }
        }
    }
    check(shapes == 40656 && cells == 2927232 && bounds == 81312);
    std::cout << "shapes=" << shapes << " cells=" << cells << " padding_bytes=" << padding
              << " bounds=" << bounds << '\n';
}
