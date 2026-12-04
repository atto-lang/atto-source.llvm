#include "oreslang/frontend/SourceIdentityCoordinateIndexV1.h"
#include <array>
#include <iostream>
#include <random>
#include <string_view>
#include <type_traits>

using atto::source_identity::CoordinateIndexV1;
static void require(bool ok) { if (!ok) throw std::runtime_error("coordinate check failed"); }
template<class F> static void reject(F action) {
    try { action(); } catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("invalid input accepted");
}
int main() {
    const std::array<std::string_view, 6> tokens{"a", "\xc3\xa9", "\xcc\x81", "\xf0\x9f\x98\x80", "\n", "\r\n"};
    std::size_t good = 0, bad = 0;
    for (unsigned n = 0; n < 7776; ++n) {
        unsigned v = n;
        std::array<unsigned, 5> sequence{};
        std::string source;
        for (auto& t : sequence) { t = v % 6; v /= 6; source += tokens[t]; }
        const CoordinateIndexV1 index(source);
        std::size_t offset = 0;
        CoordinateIndexV1::Position expected{1, 1};
        for (const auto t : sequence) {
            require(index.at(offset) == expected); ++good;
            for (std::size_t j = 1; j < tokens[t].size(); ++j) {
                reject([&] { (void)index.at(offset + j); }); ++bad;
            }
            offset += tokens[t].size();
            if (t >= 4) { ++expected.line; expected.column = 1; } else ++expected.column;
        }
        require(index.at(offset) == expected); ++good;
    }
    require(good == 46656 && bad == 38880);
    static_assert(!std::is_move_constructible_v<CoordinateIndexV1>);
    static_assert(!std::is_copy_assignable_v<CoordinateIndexV1>);
    // Exhaust all two-byte inputs against a separate closed admission predicate.
    std::size_t admittedPairs = 0, rejectedPairs = 0;
    for (unsigned a = 0; a < 256; ++a) for (unsigned b = 0; b < 256; ++b) {
        const bool expected = (a < 128 && b < 128 && b != 13 && (a != 13 || b == 10))
                           || (a >= 0xc2 && a <= 0xdf && b >= 0x80 && b <= 0xbf);
        const std::string input{static_cast<char>(a), static_cast<char>(b)};
        try {
            const CoordinateIndexV1 index(input);
            require(expected); ++admittedPairs;
        } catch (const std::invalid_argument&) {
            require(!expected); ++rejectedPairs;
        }
    }
    require(admittedPairs + rejectedPairs == 65536);
    std::cout << "65536 two-byte sequences: " << admittedPairs << " admitted, " << rejectedPairs << " rejected\n";
    for (const std::string_view text : {"\xc0\x80", "\xed\xa0\x80", "\xf0\x9f", "\xff", "\r", "\xf4\x90\x80\x80", "\xe0\x80\x80", "\xe2\x28\xa1"})
        reject([&] { (void)CoordinateIndexV1(std::string(text)); });
    reject([] { (void)CoordinateIndexV1(std::string(CoordinateIndexV1::maxSourceBytes + 1, 'a')); });
    const CoordinateIndexV1 empty("");
    require(empty.at(0) == CoordinateIndexV1::Position{1, 1});
    reject([&] { (void)empty.at(1); });
    const CoordinateIndexV1 bom("\xef\xbb\xbf" "x");
    require(bom.at(3) == CoordinateIndexV1::Position{1, 2});
    std::string large;
    for (unsigned i = 0; i < 200000; ++i) large += "a\xf0\x9f\x98\x80\r\n";
    const CoordinateIndexV1 big(large);
    std::mt19937 random(20261204);
    for (unsigned i = 0; i < 100000; ++i) {
        const auto row = static_cast<std::uint32_t>(random() % 200000);
        require(big.at(row * 7 + 5) == CoordinateIndexV1::Position{row + 1, 3});
    }
    require(big.at(large.size()) == CoordinateIndexV1::Position{200001, 1});
    std::cout << "7776 snapshots; " << good << " valid boundaries; " << bad
              << " rejected interiors; 10 invalid controls; 100000 indexed queries; 3 boundary checks passed\n";
}
