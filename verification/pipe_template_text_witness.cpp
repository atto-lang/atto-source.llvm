#include "pipe_template_text_v1.hpp"
#include <cstdlib>
#include <iostream>

namespace p = atto::pipe_template_v1;
static std::size_t checked = 0;
static void require(bool ok) { if (!ok) std::abort(); }
static std::string encode(std::string_view text) {
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' || text[i] == '|' || text.substr(i, 2) == "${") out += '\\';
        out += text[i];
    }
    return out;
}
static void round_trip(const std::string& text) {
    for (std::size_t n = 0; n <= 3; ++n) {
        const auto fence = std::string(n, '#');
        const auto source = "@" + fence + "|" + encode(text) + "|" + fence + "#tail";
        const auto span = p::scan(source, 0);
        ++checked;
        require(span.value == text && source.substr(span.end) == "#tail");
    }
}
static void enumerate(const std::string& text, unsigned remaining) {
    round_trip(text);
    if (!remaining) return;
    for (char ch : std::string_view("a|#\\${}\"'`\n")) enumerate(text + ch, remaining - 1);
}
static void reject(const std::string& text, std::string_view code) {
    ++checked;
    try { (void)p::scan(text, 0); }
    catch (const std::runtime_error& e) { require(std::string_view(e.what()) == std::string(code) + " at byte 0"); return; }
    std::abort();
}
int main() {
    enumerate("", 5);
    round_trip("café 漢字 😀\r\n");
    round_trip("\\n \\d ${name}");
    require(p::opening_pipe("@Doc", 0) == std::string_view::npos);
    require(p::opening_pipe("@#symbol", 0) == std::string_view::npos);
    require(p::scan("@##|A |# B|##", 0).value == "A |# B");
    require(p::scan("@#|a || b |> f|#", 0).value == "a || b |> f");
    require(p::scan("@" + std::string(32, '#') + "|x|" + std::string(32, '#'), 0).value == "x");
    reject("@" + std::string(33, '#') + "|x|", "E_PIPE_TEMPLATE_FENCE_LIMIT");
    reject("@##|x|#", "E_PIPE_TEMPLATE_UNTERMINATED");
    reject("@|x\\", "E_PIPE_TEMPLATE_UNTERMINATED");
    reject("@|${name}|", "E_PIPE_TEMPLATE_INTERPOLATION_UNSUPPORTED");
    reject("@|\\\\${name}|", "E_PIPE_TEMPLATE_INTERPOLATION_UNSUPPORTED");
    std::cout << "checked " << checked << " round-trip/negative cases; plus 5 boundary controls\n";
}
