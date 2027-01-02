#pragma once
// JSON for what tenants say: bounded by the length of the text, and no name twice. Only for the tenant VM's own files.
#include "oreslang/runtime/TenantVmTypes.hpp"

#include <cstring>
#include <set>
#include <utility>

namespace oreslang::runtime::vm {

constexpr int kMaxDepth = 64; // of types and of JSON. Every function that calls itself counts it down.

[[noreturn]] inline void refuse(const std::string& why) { throw ValueRefused(why); }

inline bool valid_utf8(const std::string& s) {
    for (std::size_t i = 0; i < s.size();) {
        const auto byte = [&](std::size_t at) { return at < s.size() ? static_cast<std::uint8_t>(s[at]) : 0u; };
        const unsigned first = byte(i);
        if (first < 0x80) { ++i; continue; }
        const int more = first >= 0xC2 && first < 0xE0 ? 1 : first >= 0xE0 && first < 0xF0 ? 2 : first >= 0xF0 && first < 0xF5 ? 3 : 0;
        if (!more) return false;
        unsigned code = first & (0x3Fu >> more);
        for (int k = 1; k <= more; ++k) {
            const unsigned next = byte(i + static_cast<std::size_t>(k));
            if ((next & 0xC0) != 0x80) return false;
            code = code << 6 | (next & 0x3F);
        }
        if ((more == 2 && code < 0x800) || (more == 3 && (code < 0x10000 || code > 0x10FFFF)) || (code >= 0xD800 && code < 0xE000)) return false;
        i += static_cast<std::size_t>(more) + 1;
    }
    return true;
}

struct Json {
    enum Kind { Null, Bool, Int, Text, List, Object } kind = Null;
    std::int64_t number = 0; // of Int and Bool
    std::string text;
    std::vector<Json> items;                           // of List
    std::vector<std::pair<std::string, Json>> members; // of Object, no name twice

    const Json* find(const std::string& name) const {
        for (const auto& member : members) if (member.first == name) return &member.second;
        return nullptr;
    }
};

class JsonReader {
public:
    explicit JsonReader(const std::string& text) : text_(text) {}
    Json read() {
        if (!valid_utf8(text_)) refuse("not UTF-8");
        Json out = value(kMaxDepth);
        if (peek() != '\0' || at_ != text_.size()) bad();
        return out;
    }

private:
    [[noreturn]] void bad() const { refuse("not JSON, at byte " + std::to_string(at_)); }
    char next() const { return at_ < text_.size() ? text_[at_] : '\0'; }
    char peek() {
        while (at_ < text_.size() && std::strchr(" \t\r\n", text_[at_]) && text_[at_]) ++at_;
        return next();
    }
    bool take(char c) {
        if (peek() != c || at_ == text_.size()) return false;
        ++at_;
        return true;
    }
    void need(char c) { if (!take(c)) bad(); }
    bool word(const char* w) {
        const std::size_t n = std::strlen(w);
        if (text_.compare(at_, n, w) != 0) return false;
        at_ += n;
        return true;
    }

    Json value(int depth) {
        if (depth == 0) refuse("nested too deep");
        Json out;
        const char c = peek();
        if (c == '{') {
            ++at_;
            out.kind = Json::Object;
            std::set<std::string> names;
            if (take('}')) return out;
            do {
                if (peek() != '"') bad();
                std::string name = string();
                if (!names.insert(name).second) refuse("\"" + name + "\" is there twice");
                need(':');
                out.members.emplace_back(std::move(name), value(depth - 1));
            } while (take(','));
            need('}');
        } else if (c == '[') {
            ++at_;
            out.kind = Json::List;
            if (take(']')) return out;
            do out.items.push_back(value(depth - 1)); while (take(','));
            need(']');
        } else if (c == '"') {
            out.kind = Json::Text;
            out.text = string();
        } else if (c == '-' || (c >= '0' && c <= '9')) {
            out.kind = Json::Int;
            out.number = integer();
        } else if (word("true")) {
            out.kind = Json::Bool;
            out.number = 1;
        } else if (word("false")) {
            out.kind = Json::Bool;
        } else if (!word("null")) {
            bad();
        }
        return out;
    }

    std::int64_t integer() {
        const bool negative = next() == '-';
        if (negative) ++at_;
        const std::size_t start = at_;
        const std::uint64_t most = std::uint64_t{1} << 63;
        std::uint64_t n = 0;
        while (next() >= '0' && next() <= '9') {
            const auto digit = static_cast<std::uint64_t>(next() - '0');
            if (n > (most - digit) / 10) refuse("a number that does not fit an int");
            n = n * 10 + digit;
            ++at_;
        }
        if (at_ == start || (text_[start] == '0' && at_ - start > 1)) bad();
        if (next() == '.' || next() == 'e' || next() == 'E') refuse("a number that is not an int");
        if (!negative && n == most) refuse("a number that does not fit an int");
        return static_cast<std::int64_t>(negative ? std::uint64_t{0} - n : n);
    }

    unsigned hex4() {
        unsigned n = 0;
        for (int i = 0; i < 4; ++i, ++at_) {
            const char c = next();
            const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (digit < 0) bad();
            n = n << 4 | static_cast<unsigned>(digit);
        }
        return n;
    }

    std::string string() {
        ++at_; // the quote
        std::string out;
        for (;;) {
            if (at_ == text_.size() || static_cast<std::uint8_t>(text_[at_]) < 0x20) bad();
            const char c = text_[at_++];
            if (c == '"') return out;
            if (c != '\\') { out += c; continue; }
            const char escape = next();
            ++at_;
            static const char from[] = "\"\\/bfnrt", to[] = "\"\\/\b\f\n\r\t";
            const char* const known = escape ? std::strchr(from, escape) : nullptr;
            if (known) { out += to[known - from]; continue; }
            if (escape != 'u') bad();
            unsigned code = hex4();
            if (code >= 0xD800 && code < 0xDC00) {
                if (!word("\\u")) bad();
                const unsigned low = hex4();
                if (low < 0xDC00 || low > 0xDFFF) bad();
                code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
            } else if (code >= 0xDC00 && code < 0xE000) {
                bad();
            }
            const int more = code < 0x80 ? 0 : code < 0x800 ? 1 : code < 0x10000 ? 2 : 3;
            static const unsigned lead[] = {0, 0xC0, 0xE0, 0xF0};
            out += static_cast<char>(lead[more] | code >> (6 * more));
            for (int k = more - 1; k >= 0; --k) out += static_cast<char>(0x80 | (code >> (6 * k) & 0x3F));
        }
    }

    const std::string& text_;
    std::size_t at_ = 0;
};

inline std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (const char c : s) {
        static const char from[] = "\"\\\b\f\n\r\t", to[] = "\"\\bfnrt";
        const char* const known = c ? std::strchr(from, c) : nullptr;
        if (known) {
            out += '\\';
            out += to[known - from];
        } else if (static_cast<std::uint8_t>(c) < 0x20) {
            static const char digits[] = "0123456789abcdef";
            out += "\\u00";
            out += digits[c >> 4];
            out += digits[c & 15];
        } else {
            out += c;
        }
    }
    return out + "\"";
}
} // namespace oreslang::runtime::vm
