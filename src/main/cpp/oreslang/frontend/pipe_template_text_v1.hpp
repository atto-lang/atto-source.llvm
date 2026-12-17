#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace atto::pipe_template_v1 {
inline constexpr std::size_t max_tag_bytes = 64;
struct Span { std::string value; std::size_t end; };

// Recognize malformed explicit custom openers too; never fall back to annotation.
inline bool has_opener(std::string_view source, std::size_t start) {
    if (start >= source.size()) return false;
    const auto prefix = source.substr(start, 2);
    return prefix == "@|" || prefix == "@@";
}

[[noreturn]] inline void fail(const char* code, std::size_t start) {
    throw std::runtime_error(std::string(code) + " at byte " + std::to_string(start));
}

// Source UTF-8/control admission belongs to the caller. Static text only.
inline Span scan(std::string_view source, std::size_t start) {
    if (!has_opener(source, start)) fail("E_PIPE_TEMPLATE_OPENER", start);
    std::string tag;
    auto at = start + 2;
    if (source[start + 1] == '@') {
        const auto from = at;
        while (at < source.size() && source[at] != '|') {
            const auto ch = static_cast<unsigned char>(source[at]);
            if (ch < 0x21 || ch > 0x7e || ch == '\\')
                fail("E_PIPE_TEMPLATE_TAG_CHAR", start);
            if (at - from == max_tag_bytes) fail("E_PIPE_TEMPLATE_FENCE_LIMIT", start);
            ++at;
        }
        if (at == source.size()) fail("E_PIPE_TEMPLATE_OPENER", start);
        if (at == from) fail("E_PIPE_TEMPLATE_EMPTY_TAG", start);
        tag = std::string(source.substr(from, at - from));
        ++at;
    }
    const auto close = tag + "|";
    const auto escaped_close = tag + "\\|";
    std::string value;
    while (at < source.size()) {
        if (source.substr(at, close.size()) == close)
            return {std::move(value), at + close.size()};
        if (!tag.empty() && source.substr(at, escaped_close.size()) == escaped_close) {
            value += close;
            at += escaped_close.size();
            continue;
        }
        const char ch = source[at];
        if (ch == '\\' && source.size() - at >= 2) {
            const char next = source[at + 1];
            if (next == '\\' || next == '|' || next == '$') {
                value.push_back(next);
                at += 2;
                continue;
            }
        }
        if (source.substr(at, 2) == "${") fail("E_PIPE_TEMPLATE_INTERPOLATION_UNSUPPORTED", start);
        value.push_back(ch);
        ++at;
    }
    fail("E_PIPE_TEMPLATE_UNTERMINATED", start);
}
} // namespace atto::pipe_template_v1
