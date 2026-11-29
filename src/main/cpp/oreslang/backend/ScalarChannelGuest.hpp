#pragma once
// Experimental closed-world local scalar channel AOT profile. No scheduler,
// actor transport, arbitrary effects, or general Channel<T> ABI certification.
#include <charconv>
#include <cstdint>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
namespace oreslang::scalar_channel {
class Compiler {
    enum class Kind { integer, channel, outcome };
    struct Slot { Kind kind; std::string code; unsigned capacity=0, count=0; bool closed=false; };
    std::vector<std::string> tokens;
    std::map<std::string, Slot> slots;
    std::size_t pos=0;
    std::string body;
    [[noreturn]] static void bad(const char* msg) { throw std::runtime_error(std::string("E_SCALAR_CHANNEL_PROFILE: ")+msg); }
    static bool alpha(char c) { return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'; }
    static bool digit(char c) { return c>='0'&&c<='9'; }
    const std::string& peek() const { return tokens.at(pos); }
    bool eat(std::string_view s) { if(peek()!=s)return false; ++pos;return true; }
    void need(std::string_view s) { if(!eat(s))bad("unexpected token"); }
    std::string name() { static const std::set<std::string> reserved={"pub","susp","suspends","fnc","main","int","using","io","suspend","val","let","const","Channel","Result","Option","IoError","readch","new","return","copy","take","share","borrow","close","unwrap","is_none","true","false","if","select","await","nb","try"}; auto s=peek(); if(s.empty()||!alpha(s[0])||reserved.count(s))bad("name required"); for(char c:s)if(!alpha(c)&&!digit(c))bad("name required"); ++pos;return s; }
    std::string fresh(const std::string& n, Kind k) {
        if(slots.size()>=64||slots.count(n))bad("binding budget or duplicate");
        auto v="v"+std::to_string(slots.size()); slots.emplace(n,Slot{k,v});return v;
    }
    Slot& get(const std::string& n,Kind k) { auto i=slots.find(n);if(i==slots.end()||i->second.kind!=k)bad("typed local required");return i->second; }
    std::int64_t literal() { auto t=peek();std::int64_t v=0;auto r=std::from_chars(t.data(),t.data()+t.size(),v);if(r.ec!=std::errc{}||r.ptr!=t.data()+t.size())bad("invalid integer");++pos;return v; }
    static std::string literal_code(std::int64_t v) {
        // C++ parses the magnitude of INT64_MIN before unary minus. Emit
        // only representable signed literals; never rely on unsigned narrowing.
        if(v==(-9223372036854775807LL-1))return "(-I{9223372036854775807}-I{1})";
        return "I{"+std::to_string(v)+"}";
    }
    bool literal_ahead() const { return digit(peek()[0])||peek()[0]=='-'; }
    std::string value() { if(literal_ahead())return literal_code(literal());return get(name(),Kind::integer).code; }
    void outcome_type() {
        need("Result");need("<");need("Option");need("<");need("int");need(">");need(",");need("IoError");need(">");
    }
    std::string read_binder() {
        if(peek()=="Result"){outcome_type();return name();}
        auto n=name();if(eat(":"))outcome_type();return n;
    }
    Slot& read_operand(bool assigned) {
        bool grouped=assigned&&eat("(");
        if(!(assigned&&eat("readch")))need("<<");
        auto& c=get(name(),Kind::channel);if(grouped)need(")");return c;
    }
    void send(Slot& c,const std::string& v) { if(c.closed||c.count==c.capacity)bad("write not statically ready");++c.count;body+="send("+c.code+","+v+");\n"; }
    void receive(const std::string& n,Slot& c) { if(!c.count&&!c.closed)bad("read would suspend");if(c.count)--c.count;auto id=fresh(n,Kind::outcome);body+="[[maybe_unused]] auto "+id+"=read("+c.code+");\n"; }
    void binding() {
        if(eat("Channel")) {
            need("<");need("int");need(">");auto n=name();need("=");need("Channel");need(".");need("new");need("<");need("int");need(">");need("(");auto capacity=literal();need(")");need(";");
            if(capacity<1||capacity>16)bad("capacity outside 1..16");
            auto id=fresh(n,Kind::channel);get(n,Kind::channel).capacity=static_cast<unsigned>(capacity);body+="[[maybe_unused]] Ring<"+std::to_string(capacity)+"> "+id+"{};\n";return;
        }
        if(eat("int")){auto n=name();need("=");auto v=value();need(";");auto id=fresh(n,Kind::integer);body+="[[maybe_unused]] const I "+id+"="+v+";\n";return;}
        auto n=read_binder();bool assigned=eat("=");auto& c=read_operand(assigned);need(";");receive(n,c);
    }
    void statement() {
        if(eat("val")){binding();return;}
        bool copy=eat("copy!");
        if(literal_ahead()){
            auto v=value();need(">>");auto& c=get(name(),Kind::channel);need(";");send(c,v);return;
        }
        auto n=name();
        if(eat(".")){if(copy)bad("copy requires scalar operand");need("close");need("(");need(")");need(";");auto& c=get(n,Kind::channel);c.closed=true;body+=c.code+".closed=true;\n";return;}
        if(eat("<<")){if(copy)bad("invalid sink");auto& c=get(n,Kind::channel);eat("copy!");auto v=value();need(";");send(c,v);return;}
        need(">>");
        if(eat("val")){if(copy)bad("invalid read source");auto& c=get(n,Kind::channel);auto dest=read_binder();need(";");receive(dest,c);return;}
        auto v=get(n,Kind::integer).code;auto& c=get(name(),Kind::channel);need(";");send(c,v);
    }
    std::string observation() {
        if(literal_ahead())return value();
        auto n=name();auto i=slots.find(n);if(i==slots.end())bad("unknown result");
        if(i->second.kind==Kind::integer)return i->second.code;
        auto& s=get(n,Kind::outcome);need(".");need("unwrap");need("(");need(")");need(".");need("unwrap");need("(");need(")");return "unwrap("+s.code+")";
    }
    std::string result() {
        // Explicit Option test or explicit scalar observation. No implicit read unwrap.
        if(pos+7<tokens.size()&&tokens[pos+1]=="."&&tokens[pos+6]=="is_none"){
            auto& s=get(name(),Kind::outcome);need(".");need("unwrap");need("(");need(")");need(".");need("is_none");need("(");need(")");need("?");auto yes=literal();need(":");auto no=literal();return "(is_none("+s.code+")?"+literal_code(yes)+":"+literal_code(no)+")";
        }
        auto lhs=observation();if(!eat("=="))return lhs;
        auto rhs=observation();need("?");auto yes=literal();need(":");auto no=literal();return "([&](){auto a="+lhs+";auto b="+rhs+";return a==b?"+literal_code(yes)+":"+literal_code(no)+";}())";
    }
public:
    explicit Compiler(std::string_view src) {
        if(src.size()>16384)bad("source budget");
        for(unsigned char c:src)if(c>126||(c<32&&c!='\t'&&c!='\r'&&c!='\n'))bad("unsupported source character");
        for(std::size_t i=0;i<src.size();){char c=src[i];if(c==' '||c=='\n'||c=='\r'||c=='\t'){++i;continue;}if(src.substr(i,2)=="//"){while(i<src.size()&&src[i]!='\n')++i;continue;}
            auto start=i++;
            if(alpha(c)){while(i<src.size()&&(alpha(src[i])||digit(src[i])))++i;if(src.substr(start,i-start)=="copy"&&i<src.size()&&src[i]=='!'){++i;if(i==src.size()||std::string_view(" \t\r\n").find(src[i])==std::string_view::npos)bad("copy! requires whitespace");}}
            else if(digit(c)||(c=='-'&&i<src.size()&&digit(src[i]))){while(i<src.size()&&digit(src[i]))++i;}
            else if((c=='<'||c=='>'||c=='=')&&i<src.size()&&src[i]==c)++i;
            else if(std::string_view("<>(){};:=.,?").find(c)==std::string_view::npos)bad("unsupported token");
            if(i-start>128||tokens.size()>=4096)bad("token budget");
            tokens.emplace_back(src.substr(start,i-start));
        }tokens.emplace_back("<eof>");
    }
    std::string parse() {
        need("pub");if(!eat("suspends"))need("susp");need("fnc");need("main");need("(");need(")");need(":");need("int");need("using");need("io");need(",");need("suspend");need("{");
        unsigned count=0;while(!eat("return")){if(++count>128)bad("statement budget");statement();}
        auto r=result();need(";");need("}");need("<eof>");return body+"return "+r+";\n";
    }
};
inline std::string compile(std::string_view src) {
    auto body=Compiler(src).parse();
    return R"CPP(#include <cstdint>
#include <cstddef>
#include <cstdlib>
using I=std::int64_t;
// Private fixed-storage, single-owner queue. No dynamic allocation or waiters.
template<std::size_t N> struct Ring { I values[N]{}; std::size_t head=0,tail=0,count=0; bool closed=false; };
// Typed internal attempts, not new Atto source syntax or scheduler support.
// Closed wins over full; unsuccessful attempts preserve the entire ring.
enum class WriteStatus { ok, full, closed };
enum class ReadStatus { some, empty, eof };
struct ReadAttempt { ReadStatus status; I value; };
template<std::size_t N> WriteStatus try_send(Ring<N>& c,I v){if(c.closed)return WriteStatus::closed;if(c.count==N)return WriteStatus::full;c.values[c.tail]=v;c.tail=(c.tail+1)%N;++c.count;return WriteStatus::ok;}
template<std::size_t N> ReadAttempt try_read(Ring<N>& c){if(!c.count)return {c.closed?ReadStatus::eof:ReadStatus::empty,0};auto v=c.values[c.head];c.head=(c.head+1)%N;--c.count;return {ReadStatus::some,v};}
// Preserve the existing statically-ready source subset and its Result/Option ABI.
struct Outcome { bool ok; bool some; I value; };
template<std::size_t N> void send(Ring<N>& c,I v){if(try_send(c,v)!=WriteStatus::ok)std::abort();}
template<std::size_t N> Outcome read(Ring<N>& c){auto r=try_read(c);if(r.status==ReadStatus::empty)std::abort();return {true,r.status==ReadStatus::some,r.value};}
[[maybe_unused]] static bool is_none(Outcome r){if(!r.ok)std::abort();return !r.some;}
[[maybe_unused]] static I unwrap(Outcome r){if(!r.ok||!r.some)std::abort();return r.value;}
static I guest(){
)CPP"+body+R"CPP(}
int main(){auto r=guest();if(r<0||r>125)return 126;return static_cast<int>(r);}
)CPP";
}
} // namespace oreslang::scalar_channel
