// Independent bounded integer and Boolean list frontend. Emit only compiler-generated
// temporaries and numeric constants, never source identifiers or fragments.
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
#include "../../src/main/cpp/oreslang/frontend/PrimitiveSpelling.hpp"

namespace {
using std::string;
using std::to_string;
using I = std::int64_t;
struct Token { string text; size_t offset; };
bool letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
bool digit(char c) { return c >= '0' && c <= '9'; }

std::vector<Token> lex(const string& s) {
    std::vector<Token> result;
    for (size_t i = 0; i < s.size();) {
        size_t start = i;
        char c = s[i++];
        if (string(" \n\r\t").find(c) != string::npos) continue;
        if (c == '/' && s[i] == '/') {
            while (i < s.size() && s[i] != '\n' && s[i] != '\r') ++i;
            continue;
        }
        if (letter(c)) {
            while (letter(s[i]) || digit(s[i])) ++i;
        } else if (digit(c)) {
            while (digit(s[i])) ++i;
        } else if ((c == '-' && s[i] == '>') || ((c == '<' || c == '>') && s[i] == '=')) {
            ++i;
        } else if (c == '"') {
            while (i < s.size() && s[i] != '"' && s[i] != '\n' && s[i] != '\\') ++i;
            if (s[i] != '"') throw std::runtime_error("E_LIST_STRING");
            ++i;
        } else if (string("()[]{},:;!.=<>+-*").find(c) == string::npos) {
            throw std::runtime_error("E_LIST_TOKEN at byte " + to_string(start));
        }
        string word = s.substr(start, i-start);
        word = oreslang::frontend::canonical_primitive_after(result.empty() ? "" : result.back().text, word);
        result.push_back({word, start});
        if (result.size() > 16384) throw std::runtime_error("E_LIST_TOKENS");
    }
    result.push_back({"", s.size()});
    return result;
}

enum Kind { Int, Bool, List, BoolList, EmptyLiteral, Moved };
struct Value {
    Kind kind;
    string id;
    I lo = 0, hi = 0, capacity = 0;
};

class Compiler {
    std::vector<Token> tokens;
    size_t pos = 0;
    int serial = 0, depth = 0, sites = 0;
    I slots = 0, work = 0;
    std::map<string, Value> scope;
    string entry, code;

    const string& peek() const { return tokens.at(pos).text; }
    void require(bool ok, const string& reason) const {
        if (!ok) throw std::runtime_error(reason + " at byte " + to_string(tokens.at(pos).offset));
    }
    bool take(const string& t) {
        if (peek() != t) return false;
        ++pos;
        return true;
    }
    void need(const string& t) { require(take(t), "E_LIST_EXPECTED " + t); }
    string name() {
        string n = peek();
        require(!n.empty() && letter(n[0]) && n.size() <= 128, "E_LIST_NAME");
        static const string reserved =
            " abstract actor arr as async await block break catch cb class conforms const "
            " continue contract cpu def default defer define do done elif else elseif end eq "
            " export extends false fi finally fnc for from generator gpu guard if ifnot impl "
            " implements import interface is isoactor let loop match matches module mut "
            " namespace nb neq new nlex null obj of over panic private pub quantum raise "
            " readch recover return routine rt select self shared spawn static std stop struct "
            " super susp suspends switch then throw trait trap true try type typeof types "
            " unless unsafe untrusted val void when while writech yield ";
        require(reserved.find(" " + n + " ") == string::npos, "E_LIST_NAME");
        ++pos;
        return n;
    }
    I number() {
        const auto& s = peek();
        I n = 0;
        auto [end, error] = std::from_chars(s.data(), s.data()+s.size(), n);
        require(error == std::errc{} && end == s.data()+s.size() && n <= INT32_MAX, "E_LIST_RANGE");
        ++pos;
        return n;
    }
    string fresh() { return "%v" + to_string(++serial); }
    void emit(const string& s) { code += "  " + s + "\n"; }
    string op(const string& s) {
        string id = fresh();
        emit(id + " = " + s);
        return id;
    }
    void mark(const string& id) { code += id.substr(1) + ":\n"; }
    void branch(const string& id) { emit("br label " + id); }
    string length(const Value& a) { return op("load i64, ptr " + a.id + "n"); }
    string addr(const Value& a, const string& index) {
        return op("getelementptr i64, ptr " + a.id + ", i64 " + index);
    }
    void reserve(const Value& a) {
        require(a.capacity <= 8192 - slots, "E_LIST_STORAGE");
        slots += a.capacity;
        entry += "  " + a.id + " = alloca i64, i64 " + to_string(std::max<I>(1, a.capacity))
               + "\n  " + a.id + "n = alloca i64\n";
    }
    void append(const Value& a, const Value& item) {
        auto n = length(a);
        auto slot = item.kind == Bool ? op("zext i1 " + item.id + " to i64") : item.id;
        emit("store i64 " + slot + ", ptr " + addr(a, n));
        emit("store i64 " + op("add i64 " + n + ", 1") + ", ptr " + a.id + "n");
    }
    static int precedence(const string& t) {
        if (t == "eq" || t == "neq") return 1;
        if (t == "<" || t == ">" || t == "<=" || t == ">=") return 2;
        if (t == "+" || t == "-") return 3;
        if (t == "*") return 4;
        return 0;
    }
    Value binary(const Value& a, const string& t, const Value& b) {
        if (t == "eq" && (a.kind == List || a.kind == BoolList) && a.kind == b.kind) {
            auto n = length(a);
            auto same = op("icmp eq i64 " + n + ", " + length(b));
            auto bytes = op("mul i64 " + n + ", 8");
            auto count = op("select i1 " + same + ", i64 " + bytes + ", i64 0");
            auto diff = op("call i32 @memcmp(ptr " + a.id + ", ptr " + b.id + ", i64 " + count + ")");
            auto equal = op("icmp eq i32 " + diff + ", 0");
            return {Bool, op("and i1 " + same + ", " + equal)};
        }
        require(a.kind == Int && b.kind == Int, "E_LIST_OPERAND");
        static const std::map<string,string> ops = {
            {"eq","icmp eq"},{"neq","icmp ne"},{"<","icmp slt"},{">","icmp sgt"},
            {"<=","icmp sle"},{">=","icmp sge"},{"+","add"},{"-","sub"},{"*","mul"}};
        auto id = op(ops.at(t) + " i64 " + a.id + ", " + b.id);
        if (precedence(t) < 3) return {Bool,id};
        I lo, hi;
        if (t == "+") { lo = a.lo+b.lo; hi = a.hi+b.hi; }
        else if (t == "-") { lo = a.lo-b.hi; hi = a.hi-b.lo; }
        else {
            auto bounds = std::minmax({a.lo*b.lo, a.hi*b.lo, a.lo*b.hi, a.hi*b.hi});
            lo = bounds.first;
            hi = bounds.second;
        }
        require(lo >= INT32_MIN && hi <= INT32_MAX, "E_LIST_RANGE");
        return {Int,id,lo,hi};
    }
    Value atom(I activations) {
        if (take("(")) { auto e = expr(activations); need(")"); return e; }
        if (take("-")) return binary({Int,"0"}, "-", expr(activations,5));
        if (digit(peek()[0])) { auto n = number(); return {Int,to_string(n),n,n}; }
        if (take("true")) return {Bool,"true"};
        if (take("false")) return {Bool,"false"};
        if (take("[")) {
            // Reject projection-first syntax before resolving its otherwise
            // unbound variable. Commas inside calls and nested lists belong
            // to the nested expression, never the surrounding list.
            int nesting = 0;
            bool mixed = false;
            for (size_t k = pos; k < tokens.size(); ++k) {
                const auto& t = tokens[k].text;
                if (t == "(" || t == "[") ++nesting;
                else if (t == ")" || t == "]") {
                    if (nesting == 0) break;
                    --nesting;
                } else if (!nesting && t == ",") mixed = true;
                else if (!nesting && t == "for") {
                    pos = k;
                    require(false, mixed ? "E_LIST_COMPREHENSION_MIXED" : "E_LIST_PROJECTION_FIRST");
                }
            }
            Value a{List,fresh()};
            emit("store i64 0, ptr " + a.id + "n");
            if (!take("]")) {
                do {
                    auto v = expr(activations);
                    if (!a.capacity && v.kind == Bool) a.kind = BoolList;
                    require(v.kind == (a.kind == BoolList ? Bool : Int), "E_LIST_ELEMENT");
                    append(a,v);
                    ++a.capacity;
                    a.lo = std::min(a.lo, v.lo);
                    a.hi = std::max(a.hi, v.hi);
                } while (take(","));
                need("]");
            }
            if (!a.capacity) a.kind = EmptyLiteral;
            reserve(a);
            return a;
        }
        if (peek() == "std") return comprehension(activations, false);
        auto id = name();
        require(scope.count(id) != 0, "E_LIST_SCOPE");
        require(scope.at(id).kind != Moved, "E_LIST_USE_AFTER_MOVE");
        return scope.at(id);
    }
    Value expr(I activations, int min = 1) {
        require(++depth <= 64, "E_LIST_DEPTH");
        auto out = atom(activations);
        while (precedence(peek()) >= min) {
            auto t = tokens.at(pos++).text;
            auto rhs = expr(activations, precedence(t)+1);
            out = binary(out,t,rhs);
        }
        --depth;
        return out;
    }
    Value generatorSource(I activations, bool once) {
        if ((peek() != "take" && peek() != "borrow") || tokens.at(pos+1).text != "!")
            return expr(activations);
        bool move = peek() == "take";
        require(tokens.at(pos).offset + peek().size() == tokens.at(pos+1).offset, "E_COMP_BOUNDARY");
        pos += 2;
        require(letter(peek()[0]) && tokens.at(pos+1).text == ",", "E_LIST_OWNER");
        auto id = name();
        require(scope.count(id) != 0, "E_LIST_SCOPE");
        auto src = scope.at(id);
        require(src.kind != Moved, "E_LIST_USE_AFTER_MOVE");
        require(src.kind == List || src.kind == BoolList, "E_LIST_ITERABLE");
        if (move) {
            require(once, "E_LIST_MOVE_CONTEXT");
            // Preserve a tombstone across binder extraction and restoration.
            scope.at(id).kind = Moved;
        }
        return src;
    }
    // Each recursive call owns its scope and one control-flow exit.
    // Capacity counts leaves per activation. Work counts all activations.
    Value clauses(I activations, I bound, int qualifiers, const string& dest, bool once = false) {
        if (take("->")) {
            require(qualifiers > 0 && peek()[0] != '"', "E_LIST_PROJECTION");
            require(peek() != "borrow" || tokens.at(pos+1).text != "!"
                    || tokens.at(pos+1).offset != tokens.at(pos).offset + peek().size(),
                    "E_LIST_BORROW_ESCAPE");
            auto item = expr(activations * bound);
            require(item.kind == Int || item.kind == Bool, "E_LIST_PROJECTION");
            require(peek() != ",", "E_COMP_FINAL");
            Value result{item.kind == Bool ? BoolList : List,dest,item.lo,item.hi,bound};
            append(result,item);
            return result;
        }
        require(qualifiers < 32, "E_LIST_DEPTH");
        auto enter = fresh(), end = fresh();
        if (take("when")) {
            require(qualifiers > 0, "E_COMP_CLAUSE");
            auto test = expr(activations * bound);
            require(test.kind == Bool, "E_LIST_GUARD");
            need(",");
            emit("br i1 " + test.id + ", label " + enter + ", label " + end);
            mark(enter);
            auto out = clauses(activations,bound,qualifiers+1,dest);
            branch(end);
            mark(end);
            return out;
        }
        need("for");
        auto binder = name();
        need("in");
        auto src = generatorSource(activations * bound, once);
        require(src.kind != EmptyLiteral, "E_LIST_EMPTY_SOURCE");
        require(src.kind == List || src.kind == BoolList, "E_LIST_ITERABLE");
        need(",");
        bound *= src.capacity;
        require(bound <= 65536 && activations * bound <= 65536-work, "E_LIST_WORK");
        work += activations * bound;
        auto index = fresh(), loop = fresh();
        entry += "  " + index + " = alloca i64\n";
        emit("store i64 0, ptr " + index);
        branch(loop);
        mark(loop);
        auto i = op("load i64, ptr " + index);
        auto test = op("icmp ult i64 " + i + ", " + length(src));
        emit("br i1 " + test + ", label " + enter + ", label " + end);
        mark(enter);
        auto item = op("load i64, ptr " + addr(src,i));
        auto old = scope.extract(binder);
        if (src.kind == BoolList) item = op("icmp ne i64 " + item + ", 0");
        scope.emplace(binder,Value{src.kind == BoolList ? Bool : Int,item,src.lo,src.hi});
        auto result = clauses(activations,bound,qualifiers+1,dest);
        scope.erase(binder);
        if (!old.empty()) scope.insert(std::move(old));
        emit("store i64 " + op("add i64 " + i + ", 1") + ", ptr " + index);
        branch(loop);
        mark(end);
        return result;
    }
    Value comprehension(I activations, bool direct) {
        require(++sites <= 32, "E_LIST_COUNT");
        bool shortHead = take("list");
        if (!shortHead) { need("std"); need("."); need("comprehension"); }
        bool bang = take("!");
        if (bang) {
            const auto& id = tokens.at(pos-2);
            auto off = tokens.at(pos-1).offset;
            require(direct && id.offset + id.text.size() == off && tokens.at(pos).offset > off+1,
                    "E_COMP_BOUNDARY");
        } else {
            require(!shortHead, "E_LIST_HEAD");
            need("(");
        }
        require(peek() == "for", "E_COMP_CLAUSE");
        auto dest = fresh();
        emit("store i64 0, ptr " + dest + "n");
        auto result = clauses(activations,1,0,dest,direct);
        reserve(result);
        if (bang) require(peek() == ";", "E_COMP_FINAL");
        else {
            require(peek() != ",", "E_COMP_FINAL");
            need(")");
        }
        return result;
    }
    string exitCode() {
        auto n = number();
        require(n <= 255, "E_LIST_EXIT");
        return to_string(n);
    }
public:
    explicit Compiler(const string& s): tokens(lex(s)) {}
    string compile() {
        for (auto t : {"pub","fnc","main","(",")",":","int","{"}) need(t);
        while (take("val")) {
            require(scope.size() < 127, "E_LIST_STATEMENTS");
            bool inferred = tokens.at(pos+1).text == "=";
            bool list = !inferred && take("List");
            if (list) need("<");
            bool flags = list && take("bool");
            if (!inferred && !flags) need("int");
            if (list) need(">");
            string n = name();
            require(!scope.count(n), "E_LIST_BINDING");
            need("=");
            bool comp = peek() == "std" || (peek() == "list" && tokens.at(pos+1).text == "!");
            if (inferred) require(comp, "E_LIST_DESTINATION");
            if (list) require(comp || peek() == "[", "E_LIST_DESTINATION");
            auto value = comp ? comprehension(1,true) : expr(1);
            if (list && value.kind == EmptyLiteral) value.kind = flags ? BoolList : List;
            Kind expected = flags ? BoolList : (list ? List : Int);
            require(inferred ? (value.kind == List || value.kind == BoolList) : value.kind == expected, comp ? "E_LIST_PROJECTION" : "E_LIST_DESTINATION");
            need(";");
            scope.emplace(n,value);
        }
        need("return");
        if (take("if")) {
            auto test = expr(1);
            require(test.kind == Bool, "E_LIST_CONDITION");
            need("then");
            auto yes = exitCode();
            need("else");
            auto no = exitCode();
            need("fi");
            emit("ret i32 " + op("select i1 " + test.id + ", i32 " + yes + ", i32 " + no));
        } else emit("ret i32 " + exitCode());
        need(";");
        need("}");
        require(peek().empty() && sites > 0, "E_LIST_PROGRAM");
        return "declare i32 @memcmp(ptr, ptr, i64)\ndefine i32 @main() {\nentry:\n" + entry + code + "}\n";
    }
};
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("usage: list_frontend SOURCE.atto");
        std::ifstream input(argv[1], std::ios::binary);
        if (!input) throw std::runtime_error("cannot open source");
        string source(131073, '\0');
        input.read(source.data(), source.size());
        if (!input.eof() || input.bad()) throw std::runtime_error("E_LIST_INPUT");
        source.resize(input.gcount());
        if (source.find('\0') != string::npos) throw std::runtime_error("E_LIST_NUL");
        std::cout << Compiler(source).compile();
        return std::cout ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
