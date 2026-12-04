#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace atto::source_identity {
// Host-only immutable index; the parser must bind offsets to this exact snapshot.
class CoordinateIndexV1 {
public:
    static constexpr std::size_t maxSourceBytes = 4u * 1024u * 1024u;
    struct Position {
        std::uint32_t line, column;
        bool operator==(const Position& other) const { return line == other.line && column == other.column; }
    };
    explicit CoordinateIndexV1(std::string source) : source_(std::move(source)) {
        if (source_.size() > maxSourceBytes) invalid();
        lines_.push_back(0);
        std::uint32_t extra = 0;
        for (std::uint32_t i = 0; i < source_.size();) {
            const auto start = i;
            const auto b = byte(i++);
            if (b == '\r') {
                if (i == source_.size() || byte(i++) != '\n') invalid();
                lines_.push_back(i);
            } else if (b == '\n') {
                lines_.push_back(i);
            } else if (b >= 0x80) {
                std::uint32_t scalar = 0, count = 0, minimum = 0;
                if (b >= 0xc2 && b <= 0xdf) { scalar = b & 0x1f; count = 1; minimum = 0x80; }
                else if (b >= 0xe0 && b <= 0xef) { scalar = b & 0x0f; count = 2; minimum = 0x800; }
                else if (b >= 0xf0 && b <= 0xf4) { scalar = b & 0x07; count = 3; minimum = 0x10000; }
                else invalid();
                if (count > source_.size() - i) invalid();
                for (std::uint32_t j = 0; j < count; ++j) {
                    const auto next = byte(i++);
                    if ((next & 0xc0) != 0x80) invalid();
                    scalar = (scalar << 6) | (next & 0x3f);
                }
                if (scalar < minimum || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) invalid();
                extra += count;
                extras_.emplace_back(start, extra);
            }
        }
    }
    CoordinateIndexV1(const CoordinateIndexV1&) = delete;
    CoordinateIndexV1& operator=(const CoordinateIndexV1&) = delete;
    CoordinateIndexV1(CoordinateIndexV1&&) = delete;
    CoordinateIndexV1& operator=(CoordinateIndexV1&&) = delete;
    Position at(std::size_t offset) const {
        if (offset > source_.size()) invalid();
        if (offset < source_.size() && ((byte(offset) & 0xc0) == 0x80 ||
            (offset > 0 && byte(offset) == '\n' && byte(offset - 1) == '\r'))) invalid();
        const auto o = static_cast<std::uint32_t>(offset);
        const auto next = std::upper_bound(lines_.begin(), lines_.end(), o);
        const auto start = *(next - 1);
        return {static_cast<std::uint32_t>(next - lines_.begin()), o - start - (rank(o) - rank(start)) + 1};
    }
private:
    std::string source_;
    std::vector<std::uint32_t> lines_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> extras_;
    unsigned char byte(std::size_t i) const { return static_cast<unsigned char>(source_[i]); }
    std::uint32_t rank(std::uint32_t x) const {
        const auto it = std::lower_bound(extras_.begin(), extras_.end(), x,
            [](const auto& entry, std::uint32_t value) { return entry.first < value; });
        return it == extras_.begin() ? 0 : (it - 1)->second;
    }
    [[noreturn]] static void invalid() { throw std::invalid_argument("invalid logical UTF-8 source snapshot or offset"); }
};
} // namespace atto::source_identity
