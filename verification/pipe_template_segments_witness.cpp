#include "pipe_template_segments_v1.hpp"
#include <array>
#include <cstdlib>
#include <iostream>
namespace p = atto::pipe_template_v1;
static std::size_t checked = 0;
static void require(bool ok) { if (!ok) { std::cerr << "case " << checked << '\n'; std::abort(); } }
static constexpr std::string_view tags[] = {"", "a", "aa", "333", "<<EOF", "###", "${", "{", "@", "\"", "$", "a$a"};
static std::string encode(std::string_view text) {
    std::string out;
    for (char ch : text) { if (ch == '\\' || ch == '|' || ch == '$') out += '\\'; out += ch; }
    return out;
}
static void check(const std::string& left, std::string_view tag, std::string_view expr, const std::string& right) {
    const auto prefix = tag.empty() ? std::string("@|") : "@@" + std::string(tag) + "|";
    const auto source = prefix+encode(left)+"${"+std::string(expr)+"}"+encode(right)+std::string(tag)+"|;tail";
    p::Budget b;
    const auto result = p::scan_segments(source,0,0,b);
    ++checked;
    require(result.text.size()==2 && result.holes.size()==1 && result.text[0]==left && result.text[1]==right);
    const auto h = result.holes[0];
    require(source.substr(h.begin,h.end-h.begin)==expr && source.substr(result.end)==";tail");
    p::Budget skip;
    const auto skipped = p::scan_segments(source,0,0,skip,false);
    require(skipped.end==result.end && skipped.holes.empty() && skipped.text.empty() && skip.holes==b.holes);
    p::Budget literal;
    const auto static_source = prefix+encode(left)+std::string(tag)+"|;tail";
    const auto static_result = p::scan_segments(static_source,0,0,literal);
    const auto reference = p::scan(static_source,0);
    require(static_result.end==reference.end && static_result.text.size()==1 && static_result.text[0]==reference.value && literal.holes==0);
}
static void enumerate(const std::string& text, unsigned depth) {
    for (auto tag : tags) {
        check(text,tag,"f(\"}\", /* } */ 1)","");
        check("",tag,"f(\"}\", /* } */ 1)",text);
    }
    if (!depth) return;
    for (char ch : std::string_view("a|#\\${}\"'`\n")) enumerate(text+ch,depth-1);
}
static void reject(const std::string& source, std::string_view code) {
    ++checked;
    try { p::Budget b; (void)p::scan_segments(source,0,0,b); }
    catch (const std::runtime_error& e) { require(std::string_view(e.what()).find(code)!=std::string_view::npos); return; }
    std::abort();
}
static std::string repeat(std::string_view item, unsigned n) { std::string s; while(n--) s+=item; return s; }
int main() {
    enumerate("",4);
    check("café 漢字 😀\r\n","SQL","f(\"SQL|}\")","`\\$|");
    check("","EOF","@@X|nested } EOF| X|","!");
    check("","EOF","`nested ${@|} |}`","");
    check("","EOF","f(1 // EOF| }\r\n)","");
    check("","EOF","f(/* /* } */ EOF| */ 1)","");
    check("","EOF","a | b","");
    check("","EOF","f(#\"}\")","");
    check("","EOF","{a: {b: 1}}","");
    p::Budget b;
    const std::string legacy = "`outer ${@@EOF|} ` EOF|}` tail";
    ++checked; require(p::backtick_end(legacy,1,0,b,false)==legacy.rfind('`') && b.holes==1);
    p::Budget count;
    ++checked; require(p::scan_segments("@|"+repeat("${x}",1024)+"|",0,0,count).holes.size()==1024 && count.holes==1024);
    reject("@|"+repeat("${x}",1025)+"|","HOLE_LIMIT");
    reject("@|"+repeat("${`",17)+"x"+repeat("`}",17)+"|","DEPTH_LIMIT");
    reject("@|${"+repeat("{",256)+"x"+repeat("}",257)+"|","BRACE_LIMIT");
    reject("@|${"+repeat("/*",129)+"x"+repeat("*/",129)+"x}|","COMMENT_LIMIT");
    reject("@|${}|","EMPTY_HOLE");
    reject("@|${  }|","EMPTY_HOLE");
    reject("@|${f(\"}\")|","HOLE_UNTERMINATED");
    reject("@|${f(\"oops)}|","QUOTE");
    reject("@|${f(/* oops)}|","COMMENT");
    reject("@|${f(|\"raw\"|)}|","RAW_NESTING_UNSUPPORTED");
    reject("@|${@@bad tag|x}|","TAG_CHAR");
    ++checked; try { (void)p::scan("@@SQL|SELECT ${x}SQL|",0); }
    catch (const std::runtime_error& e) { require(std::string_view(e.what()).find("INTERPOLATION_UNSUPPORTED")!=std::string_view::npos); std::cout << "PASS " << checked << " cases\n"; return 0; }
    return 1;
}
