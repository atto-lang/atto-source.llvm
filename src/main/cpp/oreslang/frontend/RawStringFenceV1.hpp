#pragma once
#include <cstddef>
#include <string_view>

namespace oreslang::frontend {
constexpr std::size_t raw_fence_max_pipes_v1 = 32;
enum class RawFenceStatusV1 { NotOpener, Accepted, Limit, Unterminated };
struct RawFenceSpanV1 {
    RawFenceStatusV1 status;
    std::size_t begin = 0, end = 0, next = 0;
};
// Byte offsets into already source-admitted UTF-8. No allocation or decoding.
inline RawFenceSpanV1 raw_fence_scan_v1(std::string_view s, std::size_t start) noexcept {
    if (start >= s.size() || s[start] != '|') return {RawFenceStatusV1::NotOpener};
    auto q = start;
    while (q < s.size() && s[q] == '|') ++q;
    if (q == s.size() || (s[q] != '\'' && s[q] != '"' && s[q] != '`'))
        return {RawFenceStatusV1::NotOpener};
    const auto count = q - start;
    if (count > raw_fence_max_pipes_v1) return {RawFenceStatusV1::Limit};
    auto at = q + 1;
    while (at < s.size()) {
        if (s[at] != s[q]) { ++at; continue; }
        auto next = at + 1;
        while (next < s.size() && s[next] == '|') ++next;
        if (next - at - 1 == count) return {RawFenceStatusV1::Accepted, q + 1, at, next};
        at = next;
    }
    return {RawFenceStatusV1::Unterminated};
}
}
