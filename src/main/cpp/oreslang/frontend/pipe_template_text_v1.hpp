#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace atto::pipe_template_v1 {
inline constexpr std::size_t max_hashes = 32;
struct Span { std::string value; std::size_t end; };

inline std::size_t opening_pipe(std::string_view source, std::size_t start) {
    if (start >= source.size() || source[start] != '@') return std::string_view::npos;
    auto at = start + 1;
    while (at < source.size() && source[at] == '#') ++at;
    return at < source.size() && source[at] == '|' ? at : std::string_view::npos;
}

[[noreturn]] inline void fail(const char* code, std::size_t start) {
    throw std::runtime_error(std::string(code) + " at byte " + std::to_string(start));
}

// Source UTF-8/control admission belongs to the caller. Only static text is
// admitted; expressions must never be reclassified as literal string data.
inline Span scan(std::string_view source, std::size_t start) {
    const auto open = opening_pipe(source, start);
    if (open == std::string_view::npos) fail("E_PIPE_TEMPLATE_OPENER", start);
    const auto hashes = open - start - 1;
    if (hashes > max_hashes) fail("E_PIPE_TEMPLATE_FENCE_LIMIT", start);
    const auto close = "|" + std::string(hashes, '#');
    std::string value;
    auto at = open + 1;
    while (at < source.size()) {
        const char ch = source[at];
        if (ch == '\\' && source.size() - at >= 2) {
            const char next = source[at + 1];
            if (next == '\\' || next == '|') {
                value.push_back(next);
                at += 2;
                continue;
            }
            if (source.substr(at, 3) == "\\${") {
                value += "${";
                at += 3;
                continue;
            }
        }
        if (source.substr(at, close.size()) == close) return {std::move(value), at + close.size()};
        if (source.substr(at, 2) == "${") fail("E_PIPE_TEMPLATE_INTERPOLATION_UNSUPPORTED", start);
        value.push_back(ch);
        ++at;
    }
    fail("E_PIPE_TEMPLATE_UNTERMINATED", start);
}
} // namespace atto::pipe_template_v1
