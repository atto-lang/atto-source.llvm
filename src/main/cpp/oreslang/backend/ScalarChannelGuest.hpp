#pragma once
// Experimental closed-world local scalar channel AOT profile. No scheduler,
// actor transport, arbitrary effects, or general Channel<T> ABI certification.
#include "oreslang/frontend/PrimitiveSpelling.hpp"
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
    enum class Kind { integer, channel, outcome, write_outcome };
    struct Slot { Kind kind; std::string code; unsigned capacity=0, count=0; bool closed=false; std::string some{}; };
    std::vector<std::string> tokens;
    std::map<std::string, Slot> slots;
    std::size_t pos=0;
    std::string body;
    bool ir=false;
    unsigned temporary=0;
    std::string tmp() { return "%t"+std::to_string(temporary++); }
    std::string id(const std::string& s) const { return ir?"%"+s:s; }
    std::string emit(const std::string& expr) { auto t=tmp();body+="  "+t+" = "+expr+"\n";return t; }
    std::string number(std::int64_t v) const { return ir?std::to_string(v):literal_code(v); }
    [[noreturn]] static void bad(const char* msg) { throw std::runtime_error(std::string("E_SCALAR_CHANNEL_PROFILE: ")+msg); }
    static bool alpha(char c) { return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||c=='_'; }
    static bool digit(char c) { return c>='0'&&c<='9'; }
    const std::string& peek() const { return tokens.at(pos); }
    bool eat(std::string_view s) { if(peek()!=s)return false; ++pos;return true; }
    void need(std::string_view s) { if(!eat(s))bad("unexpected token"); }
    std::string name() { static const std::set<std::string> reserved={"pub","susp","suspends","fnc","main","int","using","io","suspend","val","let","const","Channel","Result","Option","IoError","readch","new","return","copy","take","share","borrow","close","unwrap","is_none","true","false","if","select","await","nb","try","void","match","over","on","end","Ok","Err","Some","None","is","try_send"}; auto s=peek(); if(s.empty()||!alpha(s[0])||reserved.count(s))bad("name required"); for(char c:s)if(!alpha(c)&&!digit(c))bad("name required"); ++pos;return s; }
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
    std::string value() { if(literal_ahead())return number(literal());return id(get(name(),Kind::integer).code); }
    Kind checked_type() {
        need("Result");need("<");
        bool write=eat("void");
        if(!write){need("Option");need("<");need("int");need(">");}
        need(",");need("IoError");need(">");
        return write?Kind::write_outcome:Kind::outcome;
    }
    void outcome_type() { if(checked_type()!=Kind::outcome)bad("read result type required"); }
    std::string read_binder() {
        if(peek()=="Result"){outcome_type();return name();}
        auto n=name();if(eat(":"))outcome_type();return n;
    }
    Slot& read_operand(bool assigned) {
        bool grouped=assigned&&eat("(");
        bool prefix=(assigned&&eat("readch"))||eat("<<");
        if(!prefix&&!assigned)bad("read binder requires prefix operator");
        auto& c=get(name(),Kind::channel);
        if(!prefix)need(">>");
        if(grouped)need(")");
        return c;
    }
    void send(Slot& c,const std::string& v) {
        if(c.closed||c.count==c.capacity)bad("write not statically ready");
        ++c.count;
        if(ir)body+="  call void @send_ready(ptr "+id(c.code)+", i64 "+std::to_string(c.capacity)+", i64 "+v+")\n";
        else body+="send("+c.code+","+v+");\n";
    }
    void receive(const std::string& n,Slot& c) {
        if(!c.count&&!c.closed)bad("read would suspend");
        if(c.count)--c.count;
        auto dest=fresh(n,Kind::outcome);
        if(ir){
            auto outcome=emit("call { i1, i64 } @read_ready(ptr "+id(c.code)+", i64 "+std::to_string(c.capacity)+")");
            get(n,Kind::outcome).some=emit("extractvalue { i1, i64 } "+outcome+", 0");
            body+="  "+id(dest)+" = extractvalue { i1, i64 } "+outcome+", 1\n";
        }else body+="[[maybe_unused]] auto "+dest+"=read("+c.code+");\n";
    }
    void binding() {
        if(eat("Channel")) {
            need("<");need("int");need(">");auto n=name();need("=");need("Channel");need(".");need("new");need("<");need("int");need(">");need("(");auto capacity=literal();need(")");need(";");
            if(capacity<1||capacity>16)bad("capacity outside 1..16");
            auto id=fresh(n,Kind::channel);get(n,Kind::channel).capacity=static_cast<unsigned>(capacity);if(ir)body+="  "+this->id(id)+" = alloca %Ring, align 8\n  store %Ring zeroinitializer, ptr "+this->id(id)+", align 8\n";else body+="[[maybe_unused]] Ring<"+std::to_string(capacity)+"> "+id+"{};\n";return;
        }
        if(eat("int")){auto n=name();need("=");auto v=value();need(";");auto id=fresh(n,Kind::integer);if(ir)body+="  "+this->id(id)+" = add i64 0, "+v+"\n";else body+="[[maybe_unused]] const I "+id+"="+v+";\n";return;}
        Kind declared=Kind::outcome;bool typed=false;
        std::string n;
        if(peek()=="Result"){declared=checked_type();typed=true;n=name();}
        else {n=name();if(eat(":")){declared=checked_type();typed=true;}}
        bool assigned=eat("=");
        if(assigned&&pos+2<tokens.size()&&tokens[pos+1]=="."&&tokens[pos+2]=="try_send"){
            if(typed&&declared!=Kind::write_outcome)bad("write result type required");
            auto& c=get(name(),Kind::channel);need(".");need("try_send");need("(");auto v=value();need(")");need(";");
            auto dest=fresh(n,Kind::write_outcome);
            // This source profile is straight-line and single-owner. Update
            // the readiness witness only for the provably admitted attempt.
            // Runtime still performs the attempt and returns its own tag.
            if(!c.closed&&c.count<c.capacity)++c.count;
            if(ir)body+="  "+id(dest)+" = call i8 @try_send(ptr "+id(c.code)+", i64 "+std::to_string(c.capacity)+", i64 "+v+")\n";
            else body+="[[maybe_unused]] auto "+dest+"=try_send("+c.code+","+v+");\n";
            return;
        }
        if(typed&&declared!=Kind::outcome)bad("read result type required");
        auto& c=read_operand(assigned);need(";");receive(n,c);
    }
    void statement() {
        if(eat("val")){binding();return;}
        bool copy=eat("copy!");
        if(literal_ahead()){
            auto v=value();need(">>");auto& c=get(name(),Kind::channel);need(";");send(c,v);return;
        }
        auto n=name();
        if(eat(".")){if(copy)bad("copy requires scalar operand");need("close");need("(");need(")");need(";");auto& c=get(n,Kind::channel);c.closed=true;if(ir)body+="  call void @close_ring(ptr "+id(c.code)+")\n";else body+=c.code+".closed=true;\n";return;}
        if(eat("<<")){if(copy)bad("invalid sink");auto& c=get(n,Kind::channel);eat("copy!");auto v=value();need(";");send(c,v);return;}
        need(">>");
        if(eat("val")){if(copy)bad("invalid read source");auto& c=get(n,Kind::channel);auto dest=read_binder();need(";");receive(dest,c);return;}
        auto v=id(get(n,Kind::integer).code);auto& c=get(name(),Kind::channel);need(";");send(c,v);
    }
    std::string observation() {
        if(literal_ahead())return value();
        auto n=name();auto i=slots.find(n);if(i==slots.end())bad("unknown result");
        if(i->second.kind==Kind::integer)return id(i->second.code);
        auto& s=get(n,Kind::outcome);need(".");need("unwrap");need("(");need(")");need(".");need("unwrap");need("(");need(")");return ir?emit("call i64 @unwrap(i1 "+s.some+", i64 "+id(s.code)+")"):"unwrap("+s.code+")";
    }
    // Closed nominal patterns only; no guards, arbitrary arm effects or reflection.
    std::string pattern_binder(bool nominal) {
        need(nominal?"<":"(");auto n=name();need(nominal?">":")");return n;
    }
    void void_ok_pattern(bool nominal) {
        if(nominal){if(peek()=="<"&&pattern_binder(true)!="_")bad("void success binder must discard");}
        else if(eat("(")){if(!eat(")")){if(name()!="_")bad("void success binder must discard");need(")");}}
    }
    std::string arm_value(bool block,const std::string& binder={},const std::string& payload={}) {
        std::string v;
        if(!binder.empty()&&binder!="_"&&peek()==binder){
            need(binder);v=payload;
            if(eat("==")){
                auto rhs=number(literal());need("?");auto yes=number(literal());need(":");auto no=number(literal());
                if(ir){auto test=emit("icmp eq i64 "+v+", "+rhs);v=emit("select i1 "+test+", i64 "+yes+", i64 "+no);}
                else v="("+v+"=="+rhs+"?"+yes+":"+no+")";
            }
        }else v=number(literal());
        if(block){need(";");need("}");}
        return v;
    }
    std::string choose(const std::string& test,const std::string& yes,const std::string& no) {
        return ir?emit("select i1 "+test+", i64 "+yes+", i64 "+no):"("+test+"?"+yes+":"+no+")";
    }
    std::string option_match(const Slot& s,const std::string& option) {
        if(option=="_"||name()!=option)bad("Option subject must be the bound Ok payload");
        need("over");bool some=false,none=false;std::string yes,no;
        for(unsigned i=0;i<2;++i){
            need("on");bool nominal=eat("is");bool present=eat("Some");std::string binder;
            if(present){if(some)bad("duplicate Some arm");some=true;binder=pattern_binder(nominal);}
            else {need("None");if(none)bad("duplicate None arm");none=true;}
            need("->");bool block=eat("{");if(block)need("return");
            auto v=arm_value(block,binder,ir?id(s.code):s.code+".value");
            if(present)yes=v;else no=v;
            eat(",");
        }
        if(!some||!none)bad("exhaustive Option match required");
        need("end");return choose(ir?s.some:s.code+".some",yes,no);
    }
    // Restricted exhaustive Result match. A read's Err arm is checked but
    // unreachable in the private statically-ready profile. No error ABI claim.
    std::string checked_match() {
        auto n=name();auto at=slots.find(n);
        if(at==slots.end()||(at->second.kind!=Kind::outcome&&at->second.kind!=Kind::write_outcome))bad("checked Result required");
        auto& s=at->second;bool write=s.kind==Kind::write_outcome;need("over");
        bool ok=false,err=false;std::string yes,no;
        for(unsigned i=0;i<2;++i){
            need("on");bool nominal=eat("is");bool success=eat("Ok");std::string binder;
            if(success){if(ok)bad("duplicate Ok arm");ok=true;if(write)void_ok_pattern(nominal);else binder=pattern_binder(nominal);}
            else {need("Err");if(err)bad("duplicate Err arm");err=true;pattern_binder(nominal);}
            need("->");bool block=eat("{");if(block)need("return");
            std::string v;
            if(success&&!write&&eat("match")){
                v=option_match(s,binder);
                if(block){eat(";");need("}");}
            }else v=arm_value(block);
            if(success)yes=v;else no=v;
            eat(",");
        }
        if(!ok||!err)bad("exhaustive Result match required");
        need("end");
        if(write){auto test=ir?emit("icmp eq i8 "+id(s.code)+", 0"):s.code+"==WriteStatus::ok";return choose(test,yes,no);}
        return choose(ir?"true":s.code+".ok",yes,no);
    }
    std::string result() {
        // Explicit Option test or explicit scalar observation. No implicit read unwrap.
        if(pos+7<tokens.size()&&tokens[pos+1]=="."&&tokens[pos+6]=="is_none"){
            auto& s=get(name(),Kind::outcome);need(".");need("unwrap");need("(");need(")");need(".");need("is_none");need("(");need(")");need("?");auto yes=literal();need(":");auto no=literal();if(ir)return emit("select i1 "+s.some+", i64 "+number(no)+", i64 "+number(yes));return "(is_none("+s.code+")?"+literal_code(yes)+":"+literal_code(no)+")";
        }
        auto lhs=observation();if(!eat("=="))return lhs;
        auto rhs=observation();need("?");auto yes=literal();need(":");auto no=literal();if(ir){auto cmp=emit("icmp eq i64 "+lhs+", "+rhs);return emit("select i1 "+cmp+", i64 "+number(yes)+", i64 "+number(no));}return "([&](){auto a="+lhs+";auto b="+rhs+";return a==b?"+literal_code(yes)+":"+literal_code(no)+";}())";
    }
public:
    explicit Compiler(std::string_view src,bool direct_ir=false):ir(direct_ir) {
        if(src.size()>16384)bad("source budget");
        for(unsigned char c:src)if(c>126||(c<32&&c!='\t'&&c!='\r'&&c!='\n'))bad("unsupported source character");
        for(std::size_t i=0;i<src.size();){char c=src[i];if(c==' '||c=='\n'||c=='\r'||c=='\t'){++i;continue;}if(src.substr(i,2)=="//"){while(i<src.size()&&src[i]!='\n')++i;continue;}
            auto start=i++;
            if(alpha(c)){while(i<src.size()&&(alpha(src[i])||digit(src[i])))++i;if(src.substr(start,i-start)=="copy"&&i<src.size()&&src[i]=='!'){++i;if(i==src.size()||std::string_view(" \t\r\n").find(src[i])==std::string_view::npos)bad("copy! requires whitespace");}}
            else if(digit(c)||(c=='-'&&i<src.size()&&digit(src[i]))){while(i<src.size()&&digit(src[i]))++i;}
            else if(c=='-'&&i<src.size()&&src[i]=='>')++i;
            else if((c=='<'||c=='>'||c=='=')&&i<src.size()&&src[i]==c)++i;
            else if(std::string_view("<>(){};:=.,?").find(c)==std::string_view::npos)bad("unsupported token");
            if(i-start>128||tokens.size()>=4096)bad("token budget");
            tokens.emplace_back(oreslang::frontend::canonical_primitive_after(
                tokens.empty()?std::string_view{}:std::string_view(tokens.back()),src.substr(start,i-start)));
        }tokens.emplace_back("<eof>");
    }
    std::string parse() {
        need("pub");if(!eat("suspends")&&!eat("async"))need("susp");need("fnc");need("main");need("(");need(")");need(":");need("int");need("using");need("io");need(",");need("suspend");need("{");
        unsigned count=0;while(!eat("return")){if(++count>128)bad("statement budget");statement();}
        bool matched=eat("match");auto r=matched?checked_match():result();if(matched)eat(";");else need(";");need("}");need("<eof>");return ir?body+"  ret i64 "+r+"\n":body+"return "+r+";\n";
    }
};
// Direct LLVM IR, restricted straight-line source profile. Private stack ring
// operations use runtime indices and typed attempts. No scheduler or shared ABI.
inline std::string compile_ir(std::string_view src) {
    auto body=Compiler(src,true).parse();
    return R"IR(; atto restricted scalar channel direct IR v1
%Ring = type { [16 x i64], i64, i64, i64, i1 }
declare void @llvm.trap()
; Capacity is a compiler-validated constant in 1..16. One owner, no aliases.
; Write: 0=ok, 1=full, 2=closed. Read: 0=some, 1=empty, 2=eof.
define internal i8 @try_send(ptr %ring, i64 %cap, i64 %value) {
entry:
  %closedp = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 4
  %closed = load i1, ptr %closedp, align 1
  br i1 %closed, label %reject_closed, label %check
reject_closed:
  ret i8 2
check:
  %countp = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 3
  %count = load i64, ptr %countp, align 8
  %full = icmp eq i64 %count, %cap
  br i1 %full, label %reject_full, label %commit
reject_full:
  ret i8 1
commit:
  %tailp = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 2
  %tail = load i64, ptr %tailp, align 8
  %slot = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 0, i64 %tail
  store i64 %value, ptr %slot, align 8
  %next = add i64 %tail, 1
  %wrapped = urem i64 %next, %cap
  store i64 %wrapped, ptr %tailp, align 8
  %more = add i64 %count, 1
  store i64 %more, ptr %countp, align 8
  ret i8 0
}
define internal { i8, i64 } @try_read(ptr %ring, i64 %cap) {
entry:
  %countp = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 3
  %count = load i64, ptr %countp, align 8
  %empty = icmp eq i64 %count, 0
  br i1 %empty, label %check, label %consume
check:
  %closedp = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 4
  %closed = load i1, ptr %closedp, align 1
  %status = select i1 %closed, i8 2, i8 1
  %none = insertvalue { i8, i64 } zeroinitializer, i8 %status, 0
  ret { i8, i64 } %none
consume:
  %headp = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 1
  %head = load i64, ptr %headp, align 8
  %slot = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 0, i64 %head
  %value = load i64, ptr %slot, align 8
  %next = add i64 %head, 1
  %wrapped = urem i64 %next, %cap
  store i64 %wrapped, ptr %headp, align 8
  %less = sub i64 %count, 1
  store i64 %less, ptr %countp, align 8
  %some = insertvalue { i8, i64 } zeroinitializer, i64 %value, 1
  ret { i8, i64 } %some
}
define internal void @close_ring(ptr %ring) {
entry:
  %p = getelementptr inbounds %Ring, ptr %ring, i32 0, i32 4
  store i1 true, ptr %p, align 1
  ret void
}
define internal void @send_ready(ptr %ring, i64 %cap, i64 %value) {
entry:
  %status = call i8 @try_send(ptr %ring, i64 %cap, i64 %value)
  %ok = icmp eq i8 %status, 0
  br i1 %ok, label %done, label %bad
done:
  ret void
bad:
  call void @llvm.trap()
  unreachable
}
define internal { i1, i64 } @read_ready(ptr %ring, i64 %cap) {
entry:
  %attempt = call { i8, i64 } @try_read(ptr %ring, i64 %cap)
  %status = extractvalue { i8, i64 } %attempt, 0
  %empty = icmp eq i8 %status, 1
  br i1 %empty, label %bad, label %done
bad:
  call void @llvm.trap()
  unreachable
done:
  %some = icmp eq i8 %status, 0
  %value = extractvalue { i8, i64 } %attempt, 1
  %tagged = insertvalue { i1, i64 } zeroinitializer, i1 %some, 0
  %result = insertvalue { i1, i64 } %tagged, i64 %value, 1
  ret { i1, i64 } %result
}
define internal i64 @unwrap(i1 %some, i64 %value) {
entry:
  br i1 %some, label %ok, label %bad
ok:
  ret i64 %value
bad:
  call void @llvm.trap()
  unreachable
}
define internal i64 @guest() {
entry:
)IR"+body+R"IR(}
define i32 @main() {
entry:
  %value = call i64 @guest()
  %negative = icmp slt i64 %value, 0
  %high = icmp sgt i64 %value, 125
  %invalid = or i1 %negative, %high
  %narrow = trunc i64 %value to i32
  %result = select i1 %invalid, i32 126, i32 %narrow
  ret i32 %result
}
)IR";
}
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
