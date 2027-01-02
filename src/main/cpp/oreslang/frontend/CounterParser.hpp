#pragma once

#include "oreslang/frontend/CounterPlan.hpp"
#include "oreslang/frontend/Parser.hpp"
#include <charconv>
#include <cmath>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace oreslang::counter {

// A closed hosted profile. The shared module and its consumer use the same
// typed expressions. Only the authenticated std unit can allocate raw cells.
class Checker {
    struct Binding {
        Type type;
        bool writable;
        bool captured;
    };
    using Environment = std::unordered_map<std::string, Binding>;
    Environment locals;
    std::unordered_set<std::string> pending;
    std::unordered_set<std::string> future_names;
    const std::vector<Token>& tokens;
    const std::vector<Function>& std_functions;
    const std::vector<oreslang::Function>& core_functions;
    std::string std_name, core_name;
    std::size_t pos = 0, allocations = 0;
    bool library, async = false, child = false;
    Type result = Type::Void;
    std::string capture;

    const Token& current() const { return tokens.at(pos); }
    [[noreturn]] void fail(const std::string& what) const {
        throw std::runtime_error("hosted counter: " + what + " at byte " + std::to_string(current().offset));
    }
    bool at(std::string_view word) const { return current().kind != Token::String && current().text == word; }
    bool eat(std::string_view word) {
        if (!at(word)) return false;
        ++pos;
        return true;
    }
    void need(std::string_view word) {
        if (!eat(word)) fail("expected '" + std::string(word) + "'");
    }
    bool explicit_update() {
        return pos + 2 < tokens.size() && tokens[pos + 2].kind == Token::Symbol &&
               tokens[pos + 2].text == "<-" && eat("set");
    }
    std::string name() {
        if (current().kind != Token::Word || current().text.size() > 128) fail("expected an identifier");
        return tokens[pos++].text;
    }
    void fresh(const std::string& id) const {
        if (id == std_name || id == core_name || id == "stdio" || locals.count(id) ||
            future_names.count(id) || locals.size() >= 256)
            fail("invalid or duplicate binding " + id);
    }
    Type type() {
        if (eat("void")) return Type::Void;
        if (eat("bool")) return Type::Bool;
        if (eat("int")) return Type::Int;
        if (eat("u64")) return Type::U64;
        if (eat("float")) return Type::Float;
        need("ShardedCounter");
        need("<");
        const bool floating = eat("float");
        const bool word = !floating && eat("u64");
        if (!floating && !word) need("int");
        need(">");
        return floating ? Type::FloatHandle : word ? Type::U64Handle : Type::IntHandle;
    }
    void check(bool ok, const std::string& message = "argument type mismatch") const {
        if (!ok) fail(message);
    }
    Expr local(const std::string& id) {
        const auto it = locals.find(id);
        if (it == locals.end()) fail("unknown local " + id);
        if (it->second.captured) {
            check(handle(it->second.type) && (capture.empty() || capture == id),
                  "a CPU task may capture one immutable counter");
            capture = id;
        }
        return {Expr::Local, it->second.type, id};
    }
    std::vector<Expr> arguments(unsigned depth) {
        std::vector<Expr> args;
        need("(");
        if (!eat(")")) {
            do {
                if (args.size() >= 8) fail("too many arguments");
                args.push_back(expression(depth + 1));
                check(!handle(args.back().type) || args.back().op == Expr::Local,
                      "bind a new counter to an immutable local");
            } while (eat(","));
            need(")");
        }
        return args;
    }
    Expr call(std::string receiver, std::string member, unsigned depth) {
        auto args = arguments(depth);
        auto accepts = [&](std::initializer_list<Type> signature) {
            check(args.size() == signature.size(), "wrong argument count");
            std::size_t index = 0;
            for (auto t : signature)
                check(args[index++].type == t);
        };
        if (receiver == std_name && !library) {
            for (const auto& fn : std_functions) {
                if (fn.name != member) continue;
                check(fn.params.size() == args.size(), "wrong argument count");
                for (std::size_t i = 0; i < args.size(); ++i)
                    check(args[i].type == fn.params[i].second);
                if (handle(fn.result) && args.size() == 1 && args[0].op == Expr::Int)
                    check(args[0].integer >= 1 && args[0].integer <= 4096, "invalid counter parallelism");
                return {Expr::Std, fn.result, member, std::move(args)};
            }
            fail("unknown counter function " + member);
        }
        if (!core_name.empty() && receiver == core_name) {
            for (const auto& fn : core_functions) {
                if (!fn.exported || fn.name != member || fn.parameters.size() != args.size()) continue;
                for (std::size_t i = 0; i < args.size(); ++i)
                    check(fn.parameters[i].scalar_type == ScalarType::I64 && args[i].type == Type::Int);
                check(!fn.returns_void && fn.return_type != ScalarType::String);
                return {Expr::Core, fn.return_type == ScalarType::Bool ? Type::Bool : Type::Int, member,
                        std::move(args)};
            }
            fail("unknown core function or arity " + member);
        }
        auto object = local(receiver);
        if (object.type == Type::U64 && member == "wrapping_add") {
            accepts({Type::U64});
            return {Expr::WrappingAdd, Type::U64, {}, {std::move(object), std::move(args[0])}};
        }
        check(handle(object.type), "expected counter receiver");
        const bool floating = object.type == Type::FloatHandle;
        Type number = floating ? Type::Float : object.type == Type::U64Handle ? Type::U64 : Type::Int;
        Type output = Type::Void;
        if (member == "add")
            accepts({number});
        else if (member == "set_parallelism")
            accepts({Type::Int});
        else if (member == "load_shard" || member == "load_cell") {
            member = "load_shard";
            accepts({Type::Int});
            output = number;
        } else if (member == "retained_shards") {
            accepts({});
            output = Type::Int;
        } else
            fail("unknown counter operation " + member);
        args.insert(args.begin(), std::move(object));
        return {Expr::Intrinsic, output, member + (floating ? "_f64" : "_i64"), std::move(args)};
    }
    Expr atom(unsigned depth) {
        if (depth > 48) fail("expression depth exceeded");
        if (eat("!")) {
            auto operand = atom(depth + 1);
            check(operand.type == Type::Bool);
            return {Expr::Not, Type::Bool, {}, {std::move(operand)}};
        }
        if (eat("(")) {
            auto value = expression(depth + 1);
            need(")");
            return value;
        }
        if (eat("true")) return {Expr::Bool, Type::Bool, {}, {}, 1};
        if (eat("false")) return {Expr::Bool, Type::Bool};
        if (library && eat("new")) {
            Type t = type();
            check(handle(t));
            auto args = arguments(depth);
            check(args.empty() || (args.size() == 1 && args[0].type == Type::Int));
            const std::string ctor = args.empty() ? "automatic" : "new";
            return {Expr::Intrinsic, t, ctor + (t == Type::FloatHandle ? "_f64" : "_i64"), std::move(args)};
        }
        const bool negative = eat("-");
        if (negative || current().kind == Token::Integer || current().kind == Token::Real) {
            const auto& token = current();
            check(token.kind == Token::Integer || token.kind == Token::Real, "expected numeric literal");
            const std::string digits = (negative ? "-" : "") + token.text;
            const char* end = digits.data() + digits.size();
            Expr value;
            if (token.kind == Token::Integer && digits.size() > 3 &&
                digits.compare(digits.size() - 3, 3, "u64") == 0) {
                value = {Expr::Int, Type::U64};
                auto r = std::from_chars(digits.data(), end - 3, value.integer);
                check(!negative && r.ec == std::errc{} && r.ptr == end - 3, "invalid u64 literal");
            } else if (token.kind == Token::Integer) {
                value = {Expr::Int, Type::Int};
                std::int64_t number;
                auto r = std::from_chars(digits.data(), end, number);
                check(r.ec == std::errc{} && r.ptr == end, "invalid integer");
                value.integer = static_cast<std::uint64_t>(number);
            } else {
                value = {Expr::Float, Type::Float};
                auto r = std::from_chars(digits.data(), end, value.real);
                check(r.ec == std::errc{} && r.ptr == end && std::isfinite(value.real), "invalid float");
            }
            ++pos;
            return value;
        }
        const auto id = name();
        if (!eat(".")) return local(id);
        return call(id, name(), depth);
    }
    Expr expression(unsigned depth = 0, int minimum = 1) {
        auto left = atom(depth);
        for (unsigned count = 0;; ++count) {
            int prec = at("||") ? 1 : at("==") || at("!=") ? 2 : at("<") || at(">") ? 3 : at("+") ? 4 : 0;
            if (prec < minimum) break;
            if (count >= 32) fail("expression chain too long");
            auto op = tokens[pos++].text;
            auto right = expression(depth + 1, prec + 1);
            check(left.type == right.type);
            const Type t = left.type;
            if (op == "||")
                check(t == Type::Bool);
            else
                check(t == Type::Float || t == Type::Int || (t == Type::U64 && op != "+"));
            Expr::Op kind = op == "+"    ? Expr::Add
                            : op == "<"  ? Expr::Less
                            : op == ">"  ? Expr::Greater
                            : op == "==" ? Expr::Equal
                            : op == "!=" ? Expr::NotEqual
                                         : Expr::Or;
            Expr expr{kind, kind == Expr::Add ? t : Type::Bool};
            expr.args.push_back(std::move(left));
            expr.args.push_back(std::move(right));
            left = std::move(expr);
        }
        return left;
    }

    Statement task() {
        check(async && !child && future_names.size() < 32, "CPU task requires an async main and a free slot");
        need("<");
        need("void");
        need(">");
        Statement s{Statement::Spawn, name()};
        fresh(s.name);
        need("=");
        need("cpu");
        need("task");
        need("{");
        child = true;
        auto outer = locals;
        for (auto& entry : locals)
            entry.second.captured = true;
        capture.clear();
        s.body = block(0);
        check(!capture.empty(), "expected a counter capture");
        s.capture = capture;
        locals = std::move(outer);
        child = false;
        need("}");
        need(";");
        pending.insert(s.name);
        future_names.insert(s.name);
        return s;
    }

    std::vector<Statement> block(unsigned depth) {
        if (depth > 24) fail("block depth exceeded");
        auto outer = locals;
        std::vector<Statement> body;
        while (!at("}") && !at("fi")) {
            if (eat("return")) {
                check(library || !depth, "early return unsupported");
                Statement s{Statement::Return};
                if (!at(";")) s.expr = expression();
                check(s.expr.type == result && (result != Type::Void || s.expr.op == Expr::Empty),
                      "wrong return type");
                need(";");
                body.push_back(std::move(s));
                break;
            }
            if (library && eat("throw")) {
                need("!");
                need("new");
                need("Error");
                need("(");
                check(current().kind == Token::String && current().text == "invalid counter parallelism");
                ++pos;
                need(")");
                need(";");
                body.push_back({Statement::Fail});
                break;
            }
            if (eat("if")) {
                Statement s{Statement::If};
                s.expr = expression();
                check(s.expr.type == Type::Bool);
                if (!eat("then")) need("do");
                s.body = block(depth + 1);
                need("fi");
                body.push_back(std::move(s));
                continue;
            }
            if (eat("for")) {
                need("(");
                need("let");
                Statement s{Statement::Loop, name()};
                fresh(s.name);
                need("=");
                need("0");
                need(";");
                need(s.name);
                need("<");
                s.expr = expression();
                check(s.expr.type == Type::Int);
                need(";");
                const bool explicit_step = explicit_update();
                need(s.name);
                need(explicit_step ? "<-" : "=");
                need(s.name);
                need("+");
                need("1");
                need(")");
                need("{");
                locals.emplace(s.name, Binding{Type::Int, false, false});
                s.body = block(depth + 1);
                locals.erase(s.name);
                need("}");
                body.push_back(std::move(s));
                continue;
            }
            if (eat("await")) {
                auto id = name();
                check(!child && !depth && pending.erase(id), "await requires a live task exactly once");
                need(";");
                body.push_back({Statement::Join, id});
                continue;
            }
            bool writable = eat("let");
            if (writable || eat("val")) {
                if (!writable && eat("Future")) {
                    check(!depth, "task must be at main scope");
                    body.push_back(task());
                    continue;
                }
                Statement s{Statement::Bind, name()};
                fresh(s.name);
                const bool annotated = eat(":");
                const auto declared = annotated ? type() : Type::Void;
                need("=");
                s.expr = expression();
                check(s.expr.type != Type::Void && (!annotated || declared == s.expr.type));
                if (handle(s.expr.type)) {
                    check(!library && !child && !depth && !writable && s.expr.op == Expr::Std &&
                              ++allocations <= 32,
                          "counter must be created once in a top-level val");
                }
                need(";");
                locals.emplace(s.name, Binding{s.expr.type, writable, false});
                body.push_back(std::move(s));
                continue;
            }
            if (eat("stdio")) {
                check(!library && !child, "stdout requires main");
                need(".");
                need("stdout");
                need(".");
                need("write");
                need("(");
                Expr arg;
                if (current().kind == Token::String) {
                    check(current().text.find_first_of("\\\n\r") == std::string::npos &&
                              current().text.find('\0') == std::string::npos,
                          "escaped output text unsupported");
                    arg = {Expr::Text, Type::Text, tokens[pos++].text};
                } else
                    arg = expression();
                need(")");
                need(";");
                check(arg.type == Type::Int || arg.type == Type::U64 ||
                      arg.type == Type::Float || arg.type == Type::Text);
                std::string output = arg.type == Type::Text  ? "write_text"
                                     : arg.type == Type::Int ? "write_i64"
                                     : arg.type == Type::U64 ? "write_u64"
                                                             : "write_f64";
                body.push_back({Statement::Call, {}, {Expr::Intrinsic, Type::Void, output, {arg}}});
                continue;
            }
            const bool update = explicit_update();
            auto id = name();
            if (update || eat("=")) {
                if (update) need("<-");
                const auto it = locals.find(id);
                check(it != locals.end() && it->second.writable && !it->second.captured, "immutable binding");
                auto value = expression();
                check(value.type == it->second.type);
                body.push_back({Statement::Assign, id, std::move(value)});
            } else {
                need(".");
                auto value = call(id, name(), 0);
                check(!handle(value.type), "counter result must have an owner");
                body.push_back({Statement::Call, {}, std::move(value)});
            }
            need(";");
        }
        if (!depth) check(!body.empty() && body.back().op == Statement::Return, "missing final return");
        locals = std::move(outer);
        return body;
    }

  public:
    Checker(const std::vector<Token>& input, bool is_library, const Program& unit,
            const std::vector<Function>& functions, const Program& core)
        : tokens(input), std_functions(functions), core_functions(core.functions), library(is_library) {
        for (const auto& imp : unit.imports) {
            check(imp.local_name != "stdio", "cannot shadow stdio");
            auto& dest = imp.selected_module == "counter_math" ? core_name : std_name;
            check(dest.empty(), "duplicate module identity");
            dest = imp.local_name;
        }
    }

    void read_library(std::vector<Function>& output) {
        while (!eat("end")) {
            need("pub");
            need("fnc");
            Function fn;
            fn.name = name();
            for (const auto& previous : output)
                check(previous.name != fn.name, "duplicate function");
            need("(");
            locals.clear();
            if (!eat(")")) {
                do {
                    Type t = type();
                    auto id = name();
                    fresh(id);
                    check(t != Type::Void);
                    locals.emplace(id, Binding{t, false, false});
                    fn.params.emplace_back(id, t);
                } while (eat(","));
                need(")");
            }
            need(":");
            result = fn.result = type();
            need("{");
            fn.body = block(0);
            need("}");
            output.push_back(std::move(fn));
        }
        check(current().kind == Token::End, "extra declarations");
    }
    Function read_main() {
        need("pub");
        async = eat("async") || eat("suspends");
        need("fnc");
        need("main");
        need("(");
        need(")");
        need(":");
        need("void");
        need("{");
        Function fn;
        fn.name = "main";
        fn.body = block(0);
        need("}");
        check(pending.empty(), "every CPU task must be awaited before exit");
        check(current().kind == Token::End, "extra declarations");
        return fn;
    }
};
} // namespace oreslang::counter
