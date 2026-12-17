#include "pipe_template_segments_v1.hpp"
#include <cstdlib>
#include <iostream>
#include <regex>

namespace p = atto::pipe_template_v1;
enum class Status { close, hole, eof };
struct Result { Status status; std::string value; std::size_t end; };
static std::string regex_literal(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (std::string_view(R"(\.^$|()[]{}*+?)").find(c) != std::string_view::npos) out += '\\';
        out += c;
    }
    return out;
}
// Independent regular-expression interpreter: ordered alternatives, then an
// explicit accepting/error state. No production scanner calls in the oracle.
static Result oracle(const std::string& raw, const std::regex& rule, std::string_view tag) {
    std::string value;
    auto it = raw.cbegin();
    while (it != raw.cend()) {
        std::smatch m;
        if (!std::regex_search(it, raw.cend(), m, rule, std::regex_constants::match_continuous) || !m.length()) std::abort();
        it += m.length();
        if (m[1].matched) return {Status::close, value, static_cast<std::size_t>(it - raw.cbegin())};
        if (m[2].matched) { value += tag; value += '|'; }
        else if (m[3].matched) value += m[3].str()[1];
        else if (m[4].matched) return {Status::hole, {}, 0};
        else value += m[5].str();
    }
    return {Status::eof, {}, 0};
}
static std::size_t checked = 0, closes = 0, holes = 0, eofs = 0;
static void compare(const std::string& raw, std::string_view tag, const std::regex& rule) {
    const auto expected = oracle(raw, rule, tag);
    const auto prefix = tag.empty() ? std::string("@|") : "@@" + std::string(tag) + "|";
    const auto source = prefix + raw;
    auto require = [&](bool ok) { if (!ok) { std::cerr << "counterexample " << checked << " source=" << source << '\n'; std::abort(); } };
    ++checked;
    if (expected.status == Status::close) ++closes;
    else if (expected.status == Status::hole) ++holes;
    else ++eofs;
    try {
        const auto actual = p::scan(source, 0);
        require(expected.status == Status::close && actual.value == expected.value && actual.end == prefix.size() + expected.end);
    } catch (const std::runtime_error& e) {
        const std::string_view msg(e.what());
        require((expected.status == Status::hole && msg.find("INTERPOLATION_UNSUPPORTED") != std::string_view::npos) ||
                (expected.status == Status::eof && msg.find("UNTERMINATED") != std::string_view::npos));
    }
    // Dynamic implementation must refine the same static result whenever no
    // reachable hole exists. The oracle intentionally does not parse holes.
    if (expected.status == Status::hole) return;
    try {
        p::Budget b;
        const auto actual = p::scan_segments(source, 0, 0, b);
        require(expected.status == Status::close && actual.end == prefix.size() + expected.end && actual.text.size() == 1 && actual.text[0] == expected.value && actual.holes.empty() && b.holes == 0);
        p::Budget skip;
        const auto skipped = p::scan_segments(source, 0, 0, skip, false);
        require(skipped.end == actual.end && skipped.text.empty() && skipped.holes.empty() && skip.holes == 0);
    } catch (const std::runtime_error& e) {
        require(expected.status == Status::eof && std::string_view(e.what()).find("UNTERMINATED") != std::string_view::npos);
    }
}
static void enumerate(std::string& raw, unsigned depth, std::string_view tag, const std::regex& rule) {
    compare(raw, tag, rule);
    compare(raw + std::string(tag) + "|;tail", tag, rule);
    if (!depth) return;
    for (char c : std::string_view("ab|\\${")) { raw += c; enumerate(raw, depth - 1, tag, rule); raw.pop_back(); }
}
int main() {
    for (auto tag : {"", "a", "aa", "ab", "ba", "333", "<<EOF", "###", "${", "{", "$", "a$a"}) {
        const auto close = regex_literal(std::string(tag) + "|");
        const auto escaped = *tag ? regex_literal(std::string(tag) + "\\|") : "(?!)";
        const std::regex rule("(" + close + ")|(" + escaped + R"()|(\\[\\|$])|(\$\{)|([\s\S]))");
        std::string raw;
        enumerate(raw, 5, tag, rule);
    }
    std::cout << "PASS " << checked << " raw cases: close=" << closes << " hole=" << holes << " eof=" << eofs << '\n';
    return checked == 223944 && closes && holes && eofs ? 0 : 1;
}
