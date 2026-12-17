#include "pipe_template_text_v1.hpp"
#include <cstdlib>
#include <iostream>

namespace p = atto::pipe_template_v1;
static std::size_t checked = 0;
static constexpr std::string_view tags[] = {"", "a", "aa", "333", "<<EOF", "###", "${", "{", "@", "\"", "$", "a$a"};
static void require(bool ok) { if (!ok) { std::cerr << "case " << checked << '\n'; std::abort(); } }
static std::string encode(std::string_view text) {
    std::string out;
    for (char ch : text) {
        if (ch == '\\' || ch == '|' || ch == '$') out += '\\';
        out += ch;
    }
    return out;
}
static void round_trip(const std::string& text) {
    for (auto tag : tags) {
        const auto prefix = tag.empty() ? std::string("@|") : "@@" + std::string(tag) + "|";
        const auto source = prefix + encode(text) + std::string(tag) + "|#tail";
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
static void check(const std::string& input, std::string_view expected, std::string_view remaining) {
    ++checked;
    const auto span = p::scan(input, 0);
    require(span.value == expected && input.substr(span.end) == remaining);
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
    require(!p::has_opener("@Doc", 0));
    require(!p::has_opener("@#|", 0));
    require(!p::has_opener("@333|", 0));
    check("@@##|A |# B##|;", "A |# B", ";");
    check("@@EOF|a || b |> f EOF\\|EOF|", "a || b |> f EOF|", "");
    check("@@" + std::string(64, 'x') + "|v" + std::string(64, 'x') + "|", "v", "");
    check("@@${|${\\|${|", "${|", "");
    check("@@{|\\${|", "$", "");
    check("@@aa|aaa|", "a", "");
    check("@@A|a|A|", "a|", "");
    reject("@@" + std::string(65, 'x') + "|x|", "E_PIPE_TEMPLATE_FENCE_LIMIT");
    reject("@@|x|", "E_PIPE_TEMPLATE_EMPTY_TAG");
    reject("@@x y|", "E_PIPE_TEMPLATE_TAG_CHAR");
    reject("@@é|", "E_PIPE_TEMPLATE_TAG_CHAR");
    reject("@@x\\y|", "E_PIPE_TEMPLATE_TAG_CHAR");
    reject("@@EOF", "E_PIPE_TEMPLATE_OPENER");
    reject("@@EOF|x eof|", "E_PIPE_TEMPLATE_UNTERMINATED");
    reject("@|x\\", "E_PIPE_TEMPLATE_UNTERMINATED");
    reject("@|${name}|", "E_PIPE_TEMPLATE_INTERPOLATION_UNSUPPORTED");
    reject("@|\\\\${name}|", "E_PIPE_TEMPLATE_INTERPOLATION_UNSUPPORTED");
    std::cout << "checked " << checked << " round-trip/boundary/negative cases; plus 3 opener controls\n";
}
