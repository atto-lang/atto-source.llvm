#pragma once
#include <map>
#include <set>
#include <string>
#include <string_view>

// Common ASCII subset of the archive-session-v1 source profile.
// No native code executes during lowering. Only validated operations and
// scalar indices survive. The executable never takes a plan from argv.
namespace atto_native {
class handle_parser {
    using word = std::string_view;
    word rest, token;
    unsigned count = 0;
    bool valid = true;
    std::set<word> names;
    std::map<word, unsigned> values;
    word module, payload, db, stmt;
    bool closed = false, defer_db = false, defer_stmt = false;
    std::string code;

    static bool letter(char c) {
        return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    static bool digit(char c) { return c >= '0' && c <= '9'; }
    bool starts(word w) const { return rest.substr(0,w.size()) == w; }

    void advance() {
        token = {};
        if (++count > 30000) { valid = false; return; }
        constexpr word space = " \t\r\n\v\f";
        while (!rest.empty()) {
            if (space.find(rest.front()) != word::npos) { rest.remove_prefix(1); continue; }
            if (starts("//")) {
                auto line = rest.substr(2,rest.find_first_of("\r\n")-2);
                const auto i = line.find_first_not_of(space);
                if (i != word::npos && line.substr(i,20) == "oreslang:checked-i64") {
                    valid = false;
                    return;
                }
                rest.remove_prefix(line.size()+2);
                continue;
            }
            if (!starts("/*")) break;
            rest.remove_prefix(2);
            unsigned depth = 1;
            while (depth) {
                if (rest.empty() || depth > 64) { valid = false; return; }
                if (starts("/*")) { ++depth; rest.remove_prefix(2); }
                else if (starts("*/")) { --depth; rest.remove_prefix(2); }
                else rest.remove_prefix(1);
            }
        }
        if (rest.empty()) return;
        constexpr word literal = "\"native:archive_store\"";
        size_t size = 1;
        if (starts(literal)) size = literal.size();
        else if (letter(rest.front())) {
            while (size < rest.size() && (letter(rest[size]) || digit(rest[size]))) ++size;
        }
        token = rest.substr(0,size);
        rest.remove_prefix(size);
    }
    bool take(word w) {
        if (!valid || w.empty() || token != w) return false;
        advance();
        return valid;
    }
    bool bind(word &id) {
        if (token.empty() || token.size() > 63 || digit(token.front())) return false;
        for (char c : token) if (!(c == '_' || (c >= 'a' && c <= 'z') || digit(c))) return false;
        for (word kw : {"unsafe","mut","susp","suspends","main","int","pub","fnc","import","from",
                        "return","const","let","val","defer","await","spawn","take","borrow","share","close"})
            if (token == kw) return false;
        if (!names.insert(token).second) return false;
        id = token;
        advance();
        return valid;
    }
    bool owner(word type, word &id) {
        if (token == "NativeHandle" &&
            !(take("NativeHandle") && take("<") && take(module) && take(".") && take(type) && take(">")))
            return false;
        return bind(id);
    }
    bool emit(char op, unsigned row = 0) {
        if (code.size() >= 64*3 && op != 'r') return false;
        code += op;
        code += char('0'+row/10);
        code += char('0'+row%10);
        return true;
    }
    bool scalar(unsigned &index) {
        const auto it = values.find(token);
        if (it == values.end()) return false;
        index = it->second;
        advance();
        return valid;
    }
    bool expression(unsigned &index) {
        if (token != db && (stmt.empty() || token != stmt)) return scalar(index);
        if (closed) return false;
        const bool child = token == stmt;
        advance();
        if (!take(".")) return false;
        index = unsigned(code.size()/3);
        if (!child && take("append_blocking"))
            return take("(") && take(payload) && take(")") && emit('a');
        unsigned row;
        return take("verify_blocking") && take("(") && scalar(row) && take(",") &&
               take(payload) && take(")") && emit(child ? 's' : 'v',row);
    }
    bool statement() {
        if (take("const")) {
            word id;
            if (take("int")) {
                unsigned result;
                if (!bind(id) || !take("=") || !expression(result) || !take(";")) return false;
                values.emplace(id,result);
                return true;
            }
            if (closed || !stmt.empty() || !owner("Statement",id) || !take("=") || !take(db) ||
                !take(".") || !take("prepare_verify_blocking") || !take("(") || !take(")") || !take(";"))
                return false;
            stmt = id;
            return emit('p');
        }
        const bool deferred = take("defer");
        const bool child = !stmt.empty();
        if (closed || (child ? defer_stmt : defer_db) || !take(child ? stmt : db) ||
            !take(".") || !take("close") || !take("(") || !take(")") || !take(";")) return false;
        if (deferred) (child ? defer_stmt : defer_db) = true;
        else if (child) { stmt = {}; return emit('c'); }
        else closed = true;
        return true;
    }
public:
    explicit handle_parser(word src) : rest(src) {}
    bool parse(std::string &out) {
        if (rest.size() > 262144) return false;
        for (unsigned char c : rest) if (c == 0 || c == 27 || c >= 127) return false;
        advance();
        if (!(take("import") && bind(module) && take("from") && take("\"native:archive_store\"") &&
              take(";") && take("pub") && take("fnc") && take("main") && take("(") &&
              take("Bytes") && bind(payload) && take(")") && take(":") && take("int") &&
              take("{") && take("const") && owner("Archive",db) && take("=") && take(module) &&
              take(".") && take("open_blocking") && take("(") && take(")") && take(";"))) return false;
        while (token != "return") if (!statement()) return false;
        unsigned value;
        if (!take("return") || !expression(value) || !take(";") || !take("}") ||
            !valid || !token.empty() || !emit('r',value)) return false;
        out = code;
        return true;
    }
};

inline bool handle_plan(std::string_view source, std::string &plan) {
    plan.clear();
    return handle_parser(source).parse(plan);
}
}
