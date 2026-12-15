#pragma once
#include "pipe_template_text_v1.hpp"
#include <vector>

namespace atto::pipe_template_v1 {
struct Budget {
    std::size_t holes = 0;
    void add(std::size_t origin) {
        if (holes >= 1024) fail("E_PIPE_TEMPLATE_HOLE_LIMIT", origin);
        ++holes;
    }
};
struct Hole { std::size_t begin, end; };
struct Segments { std::vector<std::string> text; std::vector<Hole> holes; std::size_t end = 0; };
inline void depth_check(std::size_t depth, std::size_t origin) {
    if (depth > 32) fail("E_PIPE_TEMPLATE_DEPTH_LIMIT", origin);
}
inline std::size_t hole_end(std::string_view s, std::size_t at, std::size_t depth, Budget& budget, bool strict_raw);
inline Segments scan_segments(std::string_view s, std::size_t start, std::size_t depth, Budget& budget, bool collect = true);
inline std::size_t backtick_end(std::string_view s, std::size_t at, std::size_t depth, Budget& budget, bool strict_raw) {
    const auto origin = at;
    depth_check(depth, origin);
    while (at < s.size()) {
        if (s[at] == '\\') {
            if (s.size()-at < 2) fail("E_PIPE_TEMPLATE_QUOTE", origin);
            at += 2;
        } else if (s.substr(at,2) == "${") {
            budget.add(at);
            at = hole_end(s,at+2,depth+1,budget,strict_raw)+1;
        } else if (s[at] == '`') return at;
        else ++at;
    }
    fail("E_PIPE_TEMPLATE_QUOTE", origin);
}
inline std::size_t hole_end(std::string_view s, std::size_t at, std::size_t depth, Budget& budget, bool strict_raw) {
    const auto origin = at;
    depth_check(depth, origin);
    std::size_t braces = 1;
    while (at < s.size()) {
        const char ch = s[at];
        if (ch == '"' || ch == '\'') {
            ++at;
            bool closed = false;
            while (at < s.size()) {
                const char q = s[at++];
                if (q == '\\') {
                    if (at == s.size()) break;
                    ++at;
                } else if (q == ch) { closed = true; break; }
            }
            if (!closed) fail("E_PIPE_TEMPLATE_QUOTE", origin);
        } else if (has_opener(s,at)) {
            at = scan_segments(s,at,depth+1,budget,false).end;
        } else if (ch == '`') {
            at = backtick_end(s,at+1,depth+1,budget,strict_raw)+1;
        } else if (s.substr(at,2) == "//") {
            at += 2;
            while (at < s.size() && s[at] != '\r' && s[at] != '\n') ++at;
        } else if (s.substr(at,2) == "/*") {
            at += 2;
            std::size_t comments = 1;
            while (at < s.size() && comments) {
                if (s.substr(at,2) == "/*") {
                    if (++comments > 128) fail("E_PIPE_TEMPLATE_COMMENT_LIMIT", origin);
                    at += 2;
                } else if (s.substr(at,2) == "*/") { --comments; at += 2; }
                else ++at;
            }
            if (comments) fail("E_PIPE_TEMPLATE_COMMENT", origin);
        } else if (strict_raw && ch == '|') {
            while (at < s.size() && s[at] == '|') ++at;
            if (at < s.size() && (s[at] == '"' || s[at] == '\'' || s[at] == '`'))
                fail("E_PIPE_TEMPLATE_RAW_NESTING_UNSUPPORTED", origin);
        } else if (ch == '{') {
            if (++braces > 256) fail("E_PIPE_TEMPLATE_BRACE_LIMIT", origin);
            ++at;
        } else if (ch == '}') {
            if (--braces == 0) return at;
            ++at;
        } else ++at;
    }
    fail("E_PIPE_TEMPLATE_HOLE_UNTERMINATED", origin);
}
inline Segments scan_segments(std::string_view s, std::size_t start, std::size_t depth, Budget& budget, bool collect) {
    depth_check(depth,start);
    if (!has_opener(s,start)) fail("E_PIPE_TEMPLATE_OPENER",start);
    std::size_t at = start+2;
    std::string tag;
    if (s[start+1] == '@') {
        const auto from = at;
        while (at < s.size() && s[at] != '|') {
            const auto ch = static_cast<unsigned char>(s[at]);
            if (ch < 0x21 || ch > 0x7e || ch == '\\') fail("E_PIPE_TEMPLATE_TAG_CHAR",start);
            if (at-from == max_tag_bytes) fail("E_PIPE_TEMPLATE_FENCE_LIMIT",start);
            ++at;
        }
        if (at == s.size()) fail("E_PIPE_TEMPLATE_OPENER",start);
        if (at == from) fail("E_PIPE_TEMPLATE_EMPTY_TAG",start);
        tag = std::string(s.substr(from,at-from));
        ++at;
    }
    const auto close = tag+"|", escaped = tag+"\\|";
    Segments out;
    std::string text;
    while (at < s.size()) {
        if (s.substr(at,close.size()) == close) {
            if (collect) out.text.push_back(std::move(text));
            out.end = at+close.size();
            return out;
        }
        if (!tag.empty() && s.substr(at,escaped.size()) == escaped) {
            if (collect) text += close;
            at += escaped.size();
        } else if (s[at] == '\\' && s.size()-at >= 2 &&
                   (s[at+1] == '\\' || s[at+1] == '|' || s[at+1] == '$')) {
            if (collect) text += s[at+1];
            at += 2;
        } else if (s.substr(at,2) == "${") {
            budget.add(at);
            const auto begin = at+2, end = hole_end(s,begin,depth+1,budget,true);
            if (s.substr(begin,end-begin).find_first_not_of(" \t\r\n\v\f") == std::string_view::npos)
                fail("E_PIPE_TEMPLATE_EMPTY_HOLE",at);
            if (collect) {
                out.text.push_back(std::move(text));
                text.clear();
                out.holes.push_back({begin,end});
            }
            at = end+1;
        } else {
            if (collect) text += s[at];
            ++at;
        }
    }
    fail("E_PIPE_TEMPLATE_UNTERMINATED",start);
}
} // namespace atto::pipe_template_v1
