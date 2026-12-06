// Independent executable oracle for bounded typed physical layout geometry.
// Host-side layout verification only; no LLVM IR or guest execution claimed.
#include "oreslang/types/InvertedPhysicalLayoutV1.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using oreslang::InvertedScalarKind;
using oreslang::InvertedStructDecl;
using oreslang::InvertedStructField;
using oreslang::dop::abi::PhysicalLayoutKind;
using oreslang::dop::abi::PhysicalLayoutPlanV1;
using oreslang::dop::hir::Layout;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}

std::size_t align_cursor(std::size_t cursor, std::size_t alignment) {
    while (cursor % alignment != 0) ++cursor;
    return cursor;
}

struct Oracle {
    std::vector<std::vector<std::size_t>> offsets;
    std::size_t bytes = 0;
};

Oracle enumerate(const Layout& schema, PhysicalLayoutKind kind,
                std::size_t capacity, std::size_t tile_width) {
    Oracle result;
    result.offsets.assign(capacity, std::vector<std::size_t>(schema.columns()));
    std::vector<std::size_t> widths;
    std::size_t max_alignment = 1;
    for (std::size_t c = 0; c < schema.columns(); ++c) {
        widths.push_back(schema.column(c).element_bytes);
        max_alignment = std::max(max_alignment, widths.back());
    }
    auto& cursor = result.bytes;
    if (kind == PhysicalLayoutKind::Aos) {
        for (std::size_t row = 0; row < capacity; ++row) {
            for (std::size_t c = 0; c < schema.columns(); ++c) {
                cursor = align_cursor(cursor, widths[c]);
                result.offsets[row][c] = cursor;
                cursor += widths[c];
            }
            cursor = align_cursor(cursor, max_alignment);
        }
    } else if (kind == PhysicalLayoutKind::Soa) {
        for (std::size_t c = 0; c < schema.columns(); ++c) {
            cursor = align_cursor(cursor, widths[c]);
            for (std::size_t row = 0; row < capacity; ++row) {
                result.offsets[row][c] = cursor;
                cursor += widths[c];
            }
        }
    } else {
        for (std::size_t block = 0; block < capacity; block += tile_width) {
            for (std::size_t c = 0; c < schema.columns(); ++c) {
                cursor = align_cursor(cursor, widths[c]);
                for (std::size_t lane = 0; lane < tile_width; ++lane) {
                    const auto row = block + lane;
                    if (row < capacity) result.offsets[row][c] = cursor;
                    cursor += widths[c];
                }
            }
            cursor = align_cursor(cursor, max_alignment);
        }
    }
    return result;
}

Layout schema_for(const std::vector<InvertedScalarKind>& kinds) {
    InvertedStructDecl decl;
    decl.name = "PhysicalRow";
    for (std::size_t i = 0; i < kinds.size(); ++i)
        decl.fields.push_back(InvertedStructField{
            "field_" + std::to_string(i), kinds[i], true, 0});
    return Layout::from_decl(decl);
}

void check_plan(const Layout& schema, PhysicalLayoutKind kind,
                std::size_t capacity, std::size_t tile_width) {
    const auto expected = enumerate(schema, kind, capacity, tile_width);
    const auto actual = PhysicalLayoutPlanV1::make(schema, kind, capacity, tile_width);
    require(actual.total_bytes() == expected.bytes, "physical byte extent mismatch");
    require(actual.capacity() == capacity, "logical capacity mismatch");
    require(actual.columns() == schema.columns(), "column count mismatch");
    require(actual.kind() == kind, "layout kind mismatch");
    if (kind == PhysicalLayoutKind::Aosoa)
        require(actual.tile_width() == tile_width, "tile width mismatch");

    std::vector<std::pair<std::size_t, std::size_t>> intervals;
    for (std::size_t row = 0; row < capacity; ++row) {
        for (std::size_t c = 0; c < schema.columns(); ++c) {
            const auto offset = actual.offset(row, c);
            const auto width = schema.column(c).element_bytes;
            require(offset == expected.offsets[row][c], "cell offset mismatch");
            require(offset % width == 0, "scalar cell misaligned");
            require(offset <= actual.total_bytes() &&
                    width <= actual.total_bytes() - offset,
                    "scalar cell outside allocation");
            intervals.emplace_back(offset, offset + width);
        }
    }
    std::sort(intervals.begin(), intervals.end());
    for (std::size_t i = 1; i < intervals.size(); ++i)
        require(intervals[i - 1].second <= intervals[i].first,
                "two live scalar cells overlap");
    bool row_rejected = false;
    try { (void)actual.offset(capacity, 0); }
    catch (const std::out_of_range&) { row_rejected = true; }
    require(row_rejected, "padded/inactive row was admitted");
    bool column_rejected = false;
    try { (void)actual.offset(0, schema.columns()); }
    catch (const std::out_of_range&) { column_rejected = true; }
    require(column_rejected, "out-of-range column was admitted");
}

template<class F>
void must_reject(F&& fn, const char* description) {
    try { fn(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error(std::string("invalid physical layout admitted: ") + description);
}
} // namespace

int main() {
    std::size_t cases = 0, cells = 0;
    const std::vector<std::vector<InvertedScalarKind>> schemas = {
        {InvertedScalarKind::I64, InvertedScalarKind::Bool, InvertedScalarKind::F64},
        {InvertedScalarKind::Bool, InvertedScalarKind::F64, InvertedScalarKind::I64, InvertedScalarKind::Bool},
        {InvertedScalarKind::F64},
        {InvertedScalarKind::Bool},
        {InvertedScalarKind::I64, InvertedScalarKind::I64, InvertedScalarKind::Bool,
         InvertedScalarKind::F64, InvertedScalarKind::Bool}
    };
    for (const auto& kinds : schemas) {
        const auto schema = schema_for(kinds);
        for (std::size_t capacity = 1; capacity <= 17; ++capacity) {
            for (const auto kind : {PhysicalLayoutKind::Aos, PhysicalLayoutKind::Soa}) {
                check_plan(schema, kind, capacity, 1);
                ++cases;
                cells += capacity * schema.columns();
            }
            for (const auto tile : {1u, 2u, 4u, 8u, 16u, 32u, 64u, 128u, 256u, 512u, 1024u}) {
                check_plan(schema, PhysicalLayoutKind::Aosoa, capacity, tile);
                ++cases;
                cells += capacity * schema.columns();
            }
        }
    }

    const auto mixed = schema_for(schemas.front());
    for (std::size_t width = 0; width <= 1025; ++width) {
        const bool legal = width == 1 || width == 2 || width == 4 ||
            width == 8 || width == 16 || width == 32 || width == 64 ||
            width == 128 || width == 256 || width == 512 || width == 1024;
        if (legal) (void)PhysicalLayoutPlanV1::make(
            mixed, PhysicalLayoutKind::Aosoa, 3, width);
        else must_reject([&]{ (void)PhysicalLayoutPlanV1::make(
            mixed, PhysicalLayoutKind::Aosoa, 3, width); }, "noncanonical tile width");
    }

    must_reject([&]{ (void)PhysicalLayoutPlanV1::make(
        mixed, PhysicalLayoutKind::Soa, 0); }, "zero capacity");
    must_reject([&]{ (void)PhysicalLayoutPlanV1::make(
        mixed, PhysicalLayoutKind::Aos, 3, 2); }, "tile on non-AoSoA layout");
    must_reject([&]{ (void)PhysicalLayoutPlanV1::make(
        mixed, PhysicalLayoutKind::Soa, 3, 1, 1); }, "budget smaller than one schema");
    must_reject([&]{ (void)PhysicalLayoutPlanV1::make(
        mixed, PhysicalLayoutKind::Aosoa, 17, 16, 100); }, "padded partial tile exceeds budget");
    must_reject([&]{ (void)PhysicalLayoutPlanV1::make(
        mixed, PhysicalLayoutKind::Soa, 1, 1, PhysicalLayoutPlanV1::kMaxBytes + 1); },
        "caller expands ABI v1 budget");

    std::cout << "INVERTED_PHYSICAL_LAYOUT_V1_PASS cases=" << cases
              << " live_cells=" << cells << " lane_widths=1026\n";
    return 0;
}
