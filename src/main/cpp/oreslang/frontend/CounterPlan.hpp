#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace oreslang {
struct Program;
namespace counter {
struct Token {
    enum Kind { Word, Reserved, Symbol, Integer, Real, String, End } kind;
    std::string text;
    std::size_t offset;
};

// Only ModuleLoader may bind this syntax to the embedded std unit.
bool parse_unit(std::string_view source, bool library, Program& program, std::vector<Token>& body);

enum class Type { Void, Int, U64, Float, Bool, Text, IntHandle, U64Handle, FloatHandle };
inline bool handle(Type t) {
    return t == Type::IntHandle || t == Type::U64Handle || t == Type::FloatHandle;
}

struct Expr {
    enum Op {
        Empty,
        Int,
        Float,
        Bool,
        Text,
        Local,
        Std,
        Core,
        Intrinsic,
        Not,
        Add,
        WrappingAdd,
        Less,
        Greater,
        Or,
        Equal,
        NotEqual
    } op = Empty;
    Type type = Type::Void;
    std::string name{};
    std::vector<Expr> args{};
    std::uint64_t integer = 0;
    double real = 0;
};

struct Statement {
    enum Op { Bind, Assign, Call, Return, Fail, If, Loop, Spawn, Join } op;
    std::string name{};
    Expr expr{};
    std::vector<Statement> body{};
    std::string capture{};
};

struct Function {
    std::string name;
    Type result = Type::Void;
    std::vector<std::pair<std::string, Type>> params;
    std::vector<Statement> body;
};

struct Plan {
    std::vector<Function> library;
    Function main;
    std::string core_prefix;
};
} // namespace counter
} // namespace oreslang
