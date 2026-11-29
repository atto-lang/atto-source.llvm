#pragma once
// Host-side serialization of one bounded typed SSA block.
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace oreslang::ssa_v1 {
enum class Type { Int, Bool };
inline std::string quote(const std::string& s) {
    for (unsigned char c : s)
        if (c < 32 || c >= 127 || c == '"' || c == '\\')
            throw std::runtime_error("invalid SSA ASCII field");
    return "\"" + s + "\"";
}
inline const char* type_name(Type t) { return t == Type::Int ? "int" : "bool"; }
inline std::string join(const std::vector<std::string>& rows) {
    std::string out;
    for (const auto& row : rows) { if (!out.empty()) out += ','; out += row; }
    return out;
}
struct Budget {
    std::size_t defs = 0, uses = 0;
    void add(std::size_t d, std::size_t u) {
        if (d > 4096 - defs || u > 16384 - uses)
            throw std::runtime_error("SSA budget");
        defs += d; uses += u;
    }
};
struct Value { std::string id; Type type; };
struct Block {
    Budget& budget;
    std::vector<std::string> params, ops;
    explicit Block(Budget& b) : budget(b) {}
    Value param(Type t) {
        budget.add(1,0);
        Value v{"p" + std::to_string(params.size()),t};
        params.push_back("{\"id\":" + quote(v.id) + ",\"type\":" + quote(type_name(t)) + "}");
        return v;
    }
    Value operation(Type t, const std::string& op, const std::string& extra, std::size_t uses) {
        budget.add(1,uses);
        Value v{"v" + std::to_string(ops.size()),t};
        ops.push_back("{\"id\":" + quote(v.id) + ",\"type\":" + quote(type_name(t)) +
            ",\"op\":" + quote(op) + extra + "}");
        return v;
    }
    Value integer(std::int64_t n) {
        return operation(Type::Int,"const",",\"value\":" + quote(std::to_string(n)),0);
    }
    Value boolean(bool b) {
        return operation(Type::Bool,"const",std::string(",\"value\":") + (b?"true":"false"),0);
    }
    Value operands(Type t, const std::string& op, const std::vector<Value>& args,
                   const std::string& callee = "") {
        std::vector<std::string> ids;
        for (const auto& a : args) ids.push_back(quote(a.id));
        const auto target = callee.empty() ? "" : ",\"callee\":" + quote(callee);
        return operation(t,op,target + ",\"args\":[" + join(ids) + "]",args.size());
    }
    std::string finish(const std::string& id, Type result, const Value& value) {
        if (value.type != result) throw std::runtime_error("SSA return type");
        budget.add(0,1);
        return "{\"id\":" + quote(id) + ",\"params\":[" + join(params) +
            "],\"result\":" + quote(type_name(result)) + ",\"blocks\":[{\"phis\":[],\"ops\":[" +
            join(ops) + "],\"term\":{\"op\":\"return\",\"value\":" + quote(value.id) + "}}]}";
    }
};
} // namespace oreslang::ssa_v1
