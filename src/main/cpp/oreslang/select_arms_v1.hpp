// Port of select_arms_v1.rs (canonical source: atto-common-source,
// shared/select_arms_v1). Same source in, same bytes out, rejections included.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace atto::select_arms_v1 {

struct Error : std::runtime_error {
  using std::runtime_error::runtime_error;
};

namespace detail {

using Vars = std::set<std::size_t>;
enum class Ty { Int, Bool };
enum class Kind { Word, Int, Sym, End };
struct Token {
  Kind kind;
  std::string text;
  std::size_t line, col;
  bool joined;  // no space separates this token from the previous one
};

inline constexpr std::uint64_t kMax = 9223372036854775807ULL;

[[noreturn]] inline void raise(std::string_view code, const std::string& message,
                               std::size_t line, std::size_t col) {
  throw Error("E_SELECT_ARMS_" + std::string(code) + ": " + message + " at " +
              std::to_string(line) + ":" + std::to_string(col));
}

inline std::vector<Token> lex(std::string_view b) {
  if (b.size() > 65536) raise("LIMIT", "source exceeds 65536 bytes", 1, 1);
  const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; };
  const auto digit = [](char c) { return c >= '0' && c <= '9'; };
  static constexpr std::array<std::string_view, 10> wide{">>", "<<", "->", "=>", "&&", "||", "==", "!=", "<=", ">="};
  std::vector<Token> out;
  std::size_t i = 0, line = 1, start = 0, last = std::string_view::npos;
  while (i < b.size()) {
    const char c = b[i];
    const std::size_t col = i - start + 1;
    if (c == '\n') { ++i; ++line; start = i; continue; }
    if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }
    if (c == '/' && i + 1 < b.size() && b[i + 1] == '/') {
      while (i < b.size() && b[i] != '\n') ++i;
      continue;
    }
    const std::size_t from = i;
    Kind kind = Kind::Sym;
    if (letter(c)) {
      while (i < b.size() && (letter(b[i]) || digit(b[i]))) ++i;
      kind = Kind::Word;
    } else if (digit(c)) {
      while (i < b.size() && (digit(b[i]) || b[i] == '_')) ++i;
      kind = Kind::Int;
    } else if (std::find(wide.begin(), wide.end(), b.substr(i, 2)) != wide.end()) {
      i += 2;
    } else if (std::string_view("(){}<>,;:.=+-*!^").find(c) != std::string_view::npos) {
      ++i;
    } else {
      raise("SYNTAX", "unsupported character", line, col);
    }
    std::string text(b.substr(from, i - from));
    if (text == "and") { kind = Kind::Sym; text = "&&"; }
    if (text == "or") { kind = Kind::Sym; text = "||"; }
    out.push_back({kind, std::move(text), line, col, from == last});
    last = i;
  }
  out.push_back({Kind::End, "", line, b.size() - start + 1, false});
  return out;
}

enum class Op { Lit, Flag, Local, Input, Selected, Neg, Not, Arith, Compare, And, Or, If };
struct Node;
using Expr = std::shared_ptr<const Node>;
struct Node {
  Op op;
  std::string text;  // decimal literal, or the arithmetic or comparison operator
  std::size_t id = 0;
  Ty type = Ty::Int;
  bool flag = false;
  Expr a{}, b{}, c{};  // c is the condition of If
};
inline Expr node(Op op, Expr a = {}, Expr b = {}, std::string text = {}) {
  Node n{op, std::move(text)};
  n.a = std::move(a);
  n.b = std::move(b);
  return std::make_shared<const Node>(std::move(n));
}
inline Expr pick(Expr c, Expr a, Expr b) {
  Node n{Op::If, {}};
  n.c = std::move(c);
  n.a = std::move(a);
  n.b = std::move(b);
  return std::make_shared<const Node>(std::move(n));
}
inline constexpr std::int64_t kLow = -9223372036854775807LL - 1;
// The int literal for `n`. Negative literals are spelled as a subtraction.
inline std::string literal(std::int64_t n) {
  if (n >= 0) return std::to_string(n);
  return n == kLow ? "(0 - 9223372036854775807 - 1)" : "(0 - " + std::to_string(-n) + ")";
}
// Empty when the int result overflows.
inline std::optional<std::int64_t> calculate(char op, std::int64_t a, std::int64_t b) {
  constexpr std::int64_t high = 9223372036854775807LL;
  if (op == '+') {
    if (b > 0 ? a > high - b : a < kLow - b) return std::nullopt;
    return a + b;
  }
  if (op == '-') {
    if (b < 0 ? a > high + b : a < kLow + b) return std::nullopt;
    return a - b;
  }
  if (a == 0 || b == 0) return 0;
  const auto size = [](std::int64_t n) { return n < 0 ? 0 - static_cast<std::uint64_t>(n) : static_cast<std::uint64_t>(n); };
  const bool negative = (a < 0) != (b < 0);
  if (size(a) > (kMax + negative) / size(b)) return std::nullopt;
  const auto n = size(a) * size(b);
  return negative ? -static_cast<std::int64_t>(n - 1) - 1 : static_cast<std::int64_t>(n);
}
inline Ty type_of(const Expr& e) {
  switch (e->op) {
    case Op::Lit: case Op::Neg: case Op::Arith: return Ty::Int;
    case Op::Local: case Op::Input: return e->type;
    case Op::If: return type_of(e->a);
    default: return Ty::Bool;
  }
}
inline Vars join(Vars a, const Vars& b) { a.insert(b.begin(), b.end()); return a; }
// Ordinals proven present when `e` evaluates to `value`.
inline Vars facts(const Expr& e, bool value) {
  if (e->op == Op::Selected && value) return {e->id};
  if (e->op == Op::Not) return facts(e->a, !value);
  if ((e->op == Op::And && value) || (e->op == Op::Or && !value))
    return join(facts(e->a, value), facts(e->b, value));
  return {};
}

struct Channel { Ty type; std::size_t capacity; std::deque<std::size_t> queue; };
using Taken = std::vector<std::optional<std::size_t>>;
// How often an arm may win in one loop activation, and its counter.
struct Arm { std::vector<std::size_t> channels; std::size_t take; Expr body; std::uint64_t limit; std::size_t wins; };
// `first` always scans from the top. Otherwise the scan starts at `turn`.
// `live` counts the arms before the default.
struct Site {
  std::vector<Arm> arms;
  Ty type;
  std::optional<std::pair<std::size_t, Taken>> winner;
  bool first;
  std::size_t turn, live;
};
// One run of a loop. Names from `from` on belong to the current pass.
struct Activation { std::size_t from; std::map<std::size_t, std::size_t> counters; };
enum class Exit { None, Continue, Break };
enum class Holds { Value, Channel, Future };
struct Slot { Holds holds; std::size_t id; Ty type = Ty::Int; bool used = false; std::size_t line = 0, col = 0, nest = 0; bool mut = false; };
struct Input { std::string name; Ty type; };
struct Scope { std::vector<Input> inputs; bool partial; Vars proven; };
struct Code { std::string text; Vars vars; };
struct Typed { Code code; std::optional<std::int64_t> known; Ty type; };
struct Policy { std::optional<std::size_t> group; std::uint64_t limit; };
inline constexpr std::uint64_t kCount = 2147483647;

class Compiler {
 public:
  explicit Compiler(std::string_view source) : tokens_(lex(source)) {}

  std::string program() {
    eat("pub");
    if (!eat("susp") && !eat("async")) need("suspends");
    for (const auto* w : {"fnc", "main", "(", ")", ":"}) need(w);
    if (!(eat("int") || eat("i64") || eat("int64"))) fail("TYPE", "main returns int");
    need("{");
    while (!is("return") && !is("^")) statement();
    ++at_;
    operators_ = 0;
    const auto from = at_;
    const auto result = initializer();
    expect_type(from, result.type, Ty::Int);
    need(";");
    need("}");
    if (token().kind != Kind::End) fail("SYNTAX", "expected the end of the file");
    if (!selects_) fail("SYNTAX", "main has no select");
    settled(0);
    std::string out;
    for (const auto& h : helpers_) out += h;
    out += "pub fnc main(): int {\n";
    for (const auto& b : body_) out += b;
    return out + "  return " + result.code.text + ";\n}\n";
  }

 private:
  std::vector<Token> tokens_;
  std::size_t at_ = 0, depth_ = 0, operators_ = 0, values_ = 0;
  std::map<std::string, Slot, std::less<>> slots_;
  std::vector<Channel> channels_;
  std::vector<Site> sites_;
  std::optional<Scope> scope_;
  std::vector<std::string> helpers_, body_;
  std::vector<std::optional<std::int64_t>> known_;  // what each stored value computes
  std::vector<std::string> names_;  // declared names in order, so a loop pass can drop its own
  std::vector<std::uint64_t> counters_;
  std::vector<Activation> loops_;
  std::size_t steps_ = 0;
  bool dry_ = false, selects_ = false;  // dry: check only, no commits, writes or output
  bool angle_ = false;  // inside a guard, where a bare > closes the policy list

  const Token& token() const { return tokens_[at_]; }
  bool next_is(std::size_t ahead, std::string_view text) const {
    const auto& t = tokens_[std::min(at_ + ahead, tokens_.size() - 1)];
    return t.kind != Kind::End && t.kind != Kind::Int && t.text == text;
  }
  bool is(std::string_view text) const { return next_is(0, text); }
  bool any(std::initializer_list<std::string_view> words) const {
    return std::any_of(words.begin(), words.end(), [&](auto w) { return is(w); });
  }
  bool eat(std::string_view text) { const bool found = is(text); at_ += found; return found; }
  [[noreturn]] void fail_at(std::size_t at, std::string_view code, const std::string& message) const {
    raise(code, message, tokens_[at].line, tokens_[at].col);
  }
  [[noreturn]] void fail(std::string_view code, const std::string& message) const { fail_at(at_, code, message); }
  // Two symbols written without a space, such as `+=` or `..`.
  bool pair(std::string_view a, std::string_view b) {
    const bool found = is(a) && next_is(1, b) && tokens_[at_ + 1].joined;
    if (found) at_ += 2;
    return found;
  }
  void need(std::string_view text) { if (!eat(text)) fail("SYNTAX", "expected " + std::string(text)); }
  std::string name() {
    static const std::set<std::string, std::less<>> reserved{
        "pub", "susp", "suspends", "fnc", "int", "i64", "int64", "bool", "if", "then", "else", "fi", "true", "false",
        "val", "let", "const", "mut", "select", "await", "writech", "readch", "return", "nb", "try", "do", "Channel",
        "Future", "over", "end", "default", "loop", "while", "for", "break", "continue", "set"};
    if (token().kind != Kind::Word || token().text == "_" || reserved.count(token().text)) fail("SYNTAX", "expected a name");
    return tokens_[at_++].text;
  }
  void enter() { if (++depth_ > 64) fail("LIMIT", "nesting exceeds 64"); }
  void operation() {
    if (++operators_ > 256) fail("LIMIT", "expression exceeds 256 operators");
    ++at_;
  }
  std::uint64_t number(std::uint64_t max, std::string_view code) {
    if (token().kind != Kind::Int) fail("SYNTAX", "expected an integer literal");
    std::uint64_t n = 0;
    for (const char c : token().text) {
      if (c == '_') continue;
      const auto d = static_cast<std::uint64_t>(c - '0');
      if (n > (max - std::min(d, max)) / 10) fail(code, "integer out of range");
      n = n * 10 + d;
    }
    ++at_;
    return n;
  }
  std::optional<Ty> try_type() {
    if (eat("int") || eat("i64") || eat("int64")) return Ty::Int;
    if (eat("bool")) return Ty::Bool;
    return std::nullopt;
  }
  Ty scalar_type() {
    if (const auto t = try_type()) return *t;
    fail("TYPE", "expected int or bool");
  }
  Ty type_argument() { need("<"); const auto t = scalar_type(); need(">"); return t; }
  void expect_type(std::size_t at, Ty got, Ty want) const {
    const auto text = [](Ty t) { return std::string(t == Ty::Int ? "int" : "bool"); };
    if (got != want) fail_at(at, "TYPE", "expected " + text(want) + ", got " + text(got));
  }

  Expr expr() {
    enter();
    auto left = conjunction();
    while (is("||")) left = logic(left, false);
    --depth_;
    return left;
  }
  Expr conjunction() {
    auto left = comparison();
    while (is("&&")) left = logic(left, true);
    return left;
  }
  Expr logic(const Expr& left, bool conj) {
    const auto at = at_;
    operation();
    expect_type(at, type_of(left), Ty::Bool);
    const auto saved = assume(left, conj);
    const auto start = at_;
    const auto right = conj ? comparison() : conjunction();
    restore(saved);
    expect_type(start, type_of(right), Ty::Bool);
    return node(conj ? Op::And : Op::Or, left, right);
  }
  Vars assume(const Expr& e, bool value) {
    if (!scope_) return {};
    auto saved = scope_->proven;
    scope_->proven = join(saved, facts(e, value));
    return saved;
  }
  void restore(const Vars& saved) { if (scope_) scope_->proven = saved; }
  bool relation(const std::string& op) const { return is(op) && !(angle_ && op == ">"); }
  Expr comparison() {
    const auto start = at_;
    const auto left = sum();
    for (const std::string op : {"==", "!=", "<=", ">=", "<", ">"}) {
      if (!relation(op)) continue;
      operation();
      const auto from = at_;
      const auto right = sum();
      if (op != "==" && op != "!=") expect_type(start, type_of(left), Ty::Int);
      expect_type(from, type_of(right), type_of(left));
      if (any({"==", "!=", "<=", ">=", "<"}) || relation(">")) fail("SYNTAX", "comparisons do not chain");
      return node(Op::Compare, left, right, op);
    }
    return left;
  }
  Expr sum() {
    const auto start = at_;
    auto left = product();
    while (any({"+", "-"})) {
      const auto op = token().text;
      operation();
      left = arith(op, start, left, false);
    }
    return left;
  }
  Expr product() {
    const auto start = at_;
    auto left = unary();
    while (is("*")) { operation(); left = arith("*", start, left, true); }
    return left;
  }
  Expr arith(const std::string& op, std::size_t start, const Expr& left, bool tight) {
    const auto from = at_;
    const auto right = tight ? unary() : product();
    expect_type(start, type_of(left), Ty::Int);
    expect_type(from, type_of(right), Ty::Int);
    return node(Op::Arith, left, right, op);
  }
  Expr unary() {
    enter();
    Expr e;
    if (eat("-")) {
      if (token().kind == Kind::Int) {
        const auto n = number(kMax + 1, "TYPE");
        e = node(Op::Lit, {}, {}, (n == 0 ? "" : "-") + std::to_string(n));
      } else {
        const auto from = at_;
        const auto a = unary();
        expect_type(from, type_of(a), Ty::Int);
        e = node(Op::Neg, a);
      }
    } else if (eat("!")) {
      const auto from = at_;
      const auto a = unary();
      expect_type(from, type_of(a), Ty::Bool);
      e = node(Op::Not, a);
    } else {
      e = primary();
    }
    --depth_;
    return e;
  }
  std::optional<std::size_t> input(std::string_view name) const {
    if (scope_)
      for (std::size_t i = 0; i < scope_->inputs.size(); ++i)
        if (scope_->inputs[i].name == name) return i;
    return std::nullopt;
  }
  bool unproven(std::size_t i) const { return scope_->partial && !scope_->proven.count(i); }
  static Expr leaf(Op op, std::size_t id, Ty type, bool flag = false) {
    Node n{op, {}};
    n.id = id;
    n.type = type;
    n.flag = flag;
    return std::make_shared<const Node>(std::move(n));
  }
  Expr primary() {
    if (token().kind == Kind::Int) return node(Op::Lit, {}, {}, std::to_string(number(kMax, "TYPE")));
    if (eat("true")) return leaf(Op::Flag, 0, Ty::Bool, true);
    if (eat("false")) return leaf(Op::Flag, 0, Ty::Bool, false);
    if (eat("(")) {
      const bool angle = std::exchange(angle_, false);
      auto e = expr();
      angle_ = angle;
      need(")");
      return e;
    }
    if (eat("if")) {
      const auto c = condition();
      need("then");
      auto saved = assume(c, true);
      const auto a = expr();
      restore(saved);
      need("else");
      saved = assume(c, false);
      const auto from = at_;
      const auto b = expr();
      restore(saved);
      expect_type(from, type_of(b), type_of(a));
      need("fi");
      return pick(c, a, b);
    }
    if (any({"await", "select", "readch"})) fail("UNSUPPORTED", "await, select and readch must be a whole initializer");
    if (is("selected") && next_is(1, "(")) {
      at_ += 2;
      const auto at = at_;
      const auto i = input(name());
      need(")");
      if (i && unproven(*i)) return leaf(Op::Selected, *i, Ty::Bool);
      fail_at(at, "UNPROVEN", "selected() needs an unresolved binding of this arm");
    }
    const auto at = at_;
    const auto n = name();
    if (const auto i = input(n)) {
      if (unproven(*i)) fail_at(at, "UNPROVEN", n + " may be absent, guard it with selected(" + n + ")");
      return leaf(Op::Input, *i, scope_->inputs[*i].type);
    }
    const auto s = slots_.find(n);
    if (s == slots_.end()) fail_at(at, "SCOPE", "unknown name " + n);
    if (s->second.holds != Holds::Value) fail_at(at, "TYPE", n + " is not an int or bool value");
    return leaf(Op::Local, s->second.id, s->second.type);
  }
  Expr condition() {
    const auto from = at_;
    auto e = expr();
    expect_type(from, type_of(e), Ty::Bool);
    return e;
  }
  // A `do if` on one line, which opens its body with `then`.
  bool prefixed() const { return is("do") && next_is(1, "if") && token().line == tokens_[at_ + 1].line; }
  // Opens the body of an `if`. True for `do`, false for the older `then`.
  bool opener(bool prefixed) {
    if (prefixed) need("then");
    else if (eat("do")) return true;
    else if (!eat("then")) fail("SYNTAX", "expected do or then");
    return false;
  }
  // The optional `do` of `else do`, which belongs to `if ... do` only.
  void else_do(bool marked) {
    if (!is("do") || prefixed()) return;
    if (!marked) fail("SYNTAX", "else do needs if ... do");
    if (token().line != tokens_[at_ - 1].line) fail("SYNTAX", "do after else belongs on the same line");
    ++at_;
  }
  // The last `;` of a body, which is optional before `else`, `fi` or `}`.
  void last_semicolon() { if (!any({"else", "fi", "}"})) need(";"); }
  void end_if() { need("fi"); eat(";"); }
  Expr block() {
    enter();
    Expr e;
    if (eat("return") || eat("^")) {
      e = expr();
      last_semicolon();
    } else if (is("if") || prefixed()) {
      const bool prefix = eat("do");
      ++at_;
      const auto c = condition();
      const bool marked = opener(prefix);
      auto saved = assume(c, true);
      const auto a = block();
      restore(saved);
      const bool has_else = eat("else");
      if (has_else) else_do(marked);
      else end_if();
      saved = assume(c, false);
      const auto from = at_;
      const auto b = block();
      restore(saved);
      expect_type(from, type_of(b), type_of(a));
      if (has_else) end_if();
      e = pick(c, a, b);
    } else {
      fail("SYNTAX", "arm block must end every path with ^ value or return value");
    }
    --depth_;
    return e;
  }

  std::uint64_t duration() {
    static const std::map<std::string, std::uint64_t, std::less<>> units{
        {"ns", 1}, {"us", 1000}, {"ms", 1000000}, {"s", 1000000000}, {"m", 60000000000}, {"h", 3600000000000}};
    const auto at = at_;
    const auto n = number(kMax, "POLICY");
    const auto unit = units.find(token().text);
    if (!token().joined || unit == units.end()) fail_at(at, "POLICY", "duration needs a unit: ns, us, ms, s, m or h");
    ++at_;
    if (n == 0 || n > kMax / unit->second) fail_at(at, "POLICY", "duration out of range");
    return n * unit->second;
  }
  // `group` is empty without a combination, otherwise the count to take; 0 means
  // all. `limit` is how often the arm may win in one loop activation.
  Policy policies(bool once) {
    std::optional<std::size_t> group;
    const std::uint64_t usual = once ? 1 : kCount;
    if (!eat("<")) return {group, usual};
    const auto open = at_;
    std::map<std::string, std::uint64_t, std::less<>> seen;
    do {
      const auto at = at_;
      const auto key = token().text;
      const auto one_of = [&](std::initializer_list<std::string_view> w) { return std::find(w.begin(), w.end(), key) != w.end(); };
      if (token().kind != Kind::Word) fail("POLICY", "expected an arm policy");
      ++at_;
      const bool combination = one_of({"all", "any", "quorum"});
      if (seen.count(key)) fail_at(at, "POLICY", "duplicate policy " + key);
      if (combination && group) fail_at(at, "POLICY", "use one of all, any or quorum");
      if ((key == "count" && !once) || (key == "limit" && once)) fail_at(at, "POLICY", "once takes count, other arms take limit");
      if (!loops_.empty() && one_of({"rl", "cooldown"}))
        fail_at(at, "UNSUPPORTED", key + " in a loop depends on time, which this profile does not know");
      std::uint64_t n = 0;
      if (one_of({"quorum", "limit", "count", "rl", "burst"})) {
        need("=");
        n = number(kCount, "POLICY");
        if (n == 0) fail_at(at, "POLICY", key + " must be positive");
      } else if (one_of({"per", "cooldown"})) {
        need("=");
        n = duration();
      } else if (key == "guard") {
        need("=");
        n = guard();
      } else if (!combination) {
        fail_at(at, "POLICY", "unknown policy " + key);
      }
      if (combination) group = key == "all" ? 0 : key == "any" ? 1 : static_cast<std::size_t>(n);
      seen.emplace(key, n);
    } while (eat(","));
    need(">");
    const auto rl = seen.count("rl") ? seen["rl"] : 0;
    if (rl == 0 && (seen.count("per") || seen.count("burst"))) fail_at(open, "POLICY", "per and burst require rl");
    if (seen.count("burst") && seen["burst"] > rl) fail_at(open, "POLICY", "burst cannot exceed rl");
    if (seen.count("guard") && seen["guard"] == 0) return {group, 0};
    return {group, seen.count("count") ? seen["count"] : seen.count("limit") ? seen["limit"] : usual};
  }
  // The value of a guard, read once when the select starts.
  std::uint64_t guard() {
    operators_ = 0;
    angle_ = true;
    const auto at = at_;
    const auto e = expr();
    angle_ = false;
    if (type_of(e) != Ty::Bool) fail_at(at, "TYPE", "a guard is a bool, and a comparison with > needs parentheses");
    return static_cast<std::uint64_t>(decide(at, e, "guard is not known"));
  }
  std::size_t channel() {
    const auto at = at_;
    const auto n = name();
    const auto s = slots_.find(n);
    if (s == slots_.end()) fail_at(at, "SCOPE", "unknown name " + n);
    if (s->second.holds != Holds::Channel) fail_at(at, "TYPE", n + " is not a Channel");
    return s->second.id;
  }
  std::pair<std::size_t, std::size_t> receive(std::vector<Input>& inputs) {
    const bool legacy = eat("readch");
    if (any({"await", "writech"})) fail("UNSUPPORTED", "only channel receives are in this profile");
    const auto from = at_;
    const auto id = channel();
    const auto type = channels_[id].type;
    if (is("<<")) fail("UNSUPPORTED", "only channel receives are in this profile");
    need(legacy ? ":" : ">>");
    if (eat("_")) { inputs.push_back({"", type}); return {from, id}; }
    if (is("const") && !legacy) fail("SYNTAX", "a received value binds with val or let");
    const bool bound = eat("val") || eat("let") || (legacy && eat("const"));
    if (!bound && !legacy) fail("SYNTAX", "expected val, let or _");
    auto type_at = at_;
    auto declared = try_type();
    const auto name_at = at_;
    const auto n = name();
    if (!declared && !legacy && eat(":")) { type_at = at_; declared = scalar_type(); }
    if (declared) expect_type(type_at, *declared, type);
    if (slots_.count(n) || std::any_of(inputs.begin(), inputs.end(), [&](const auto& x) { return x.name == n; }))
      fail_at(name_at, "SCOPE", n + " is already declared");
    inputs.push_back({n, type});
    return {from, id};
  }
  Expr arm_body(Scope scope) {
    if (is("=>")) fail("SYNTAX", "select arms use ->");
    need("->");
    scope_ = std::move(scope);
    operators_ = 0;
    const bool braced = eat("{");
    auto body = braced ? block() : expr();
    scope_.reset();
    if (braced) need("}");
    return body;
  }
  std::size_t select() {
    const auto start = at_;
    need("select");
    if (any({"(", "from", "live", "random"})) fail("UNSUPPORTED", "counted, random and dynamic selection are not in this profile");
    std::optional<Ty> result;
    if (is("<")) {
      if (next_is(1, "void")) fail("UNSUPPORTED", "select<void> is not in this profile");
      result = type_argument();
    }
    const bool first = eat("first");
    if (!first) eat("fair");
    const std::string close = eat("over") ? "end" : "}";
    if (close == "}") need("{");
    Site site{{}, Ty::Int, {}, first, 0, 0};
    bool fallback = false;
    std::size_t endpoints = 0;
    while (!is(close)) {
      if (fallback) fail("SYNTAX", "default must be the last arm");
      const auto at = at_;
      if (site.arms.size() >= 64) fail("LIMIT", "select exceeds 64 arms");
      Arm arm{{}, 0, {}, kCount, 0};
      std::vector<Input> inputs;
      bool partial = false;
      if (eat("default")) {
        eat(":");
        fallback = true;
      } else {
        const bool once = is("once");
        if (!any({"case", "when", "upon", "ready", "once"})) fail("SYNTAX", "expected case, when, upon, ready, once or default");
        ++at_;
        const auto [group, limit] = policies(once);
        arm.limit = limit;
        if (!group && is("(")) fail("GROUP", "a combination needs all, any or quorum=N");
        if (group) need("(");
        const bool grouped = group.has_value();
        do {
          const auto [from, id] = receive(inputs);
          if (std::find(arm.channels.begin(), arm.channels.end(), id) != arm.channels.end())
            fail_at(from, "GROUP", "a combination cannot repeat a channel");
          arm.channels.push_back(id);
          ++endpoints;
          if (arm.channels.size() > 16) fail_at(from, "LIMIT", "combination exceeds 16 inputs");
          if (endpoints > 256) fail_at(from, "LIMIT", "select exceeds 256 inputs");
        } while (grouped && eat(","));
        arm.take = arm.channels.size();
        if (group) {
          need(")");
          if (arm.channels.size() < 2) fail_at(at, "GROUP", "a combination needs at least two inputs");
          if (*group > arm.channels.size()) fail_at(at, "GROUP", "quorum exceeds the number of inputs");
          if (*group) arm.take = *group;
          partial = arm.take < arm.channels.size();
        }
      }
      arm.body = arm_body({std::move(inputs), partial, {}});
      if (result) expect_type(at, type_of(arm.body), *result);
      else result = type_of(arm.body);
      arm.wins = counter(at);
      site.arms.push_back(std::move(arm));
      const bool ended = tokens_[at_ - 1].text == "}";
      if (!eat(";") && !eat(",") && !ended && !is(close)) fail("SYNTAX", "expected ; or , between arms");
    }
    ++at_;
    if (site.arms.empty()) fail_at(start, "SYNTAX", "select needs at least one arm");
    site.type = *result;
    site.turn = counter(start);
    site.live = site.arms.size() - fallback;
    selects_ = true;
    sites_.push_back(std::move(site));
    commit(sites_.back());
    return sites_.size() - 1;
  }
  // The commit counter of an arm, or the turn of a select. The nearest loop
  // activation owns it, so every pass through that loop shares it.
  std::size_t counter(std::size_t key) {
    const auto fresh = counters_.size();
    const auto id = loops_.empty() ? fresh : loops_.back().counters.emplace(key, fresh).first->second;
    if (id == fresh) counters_.push_back(0);
    return id;
  }
  void commit(Site& site) {
    if (dry_ || site.winner) return;
    const std::size_t turn = site.first ? 0 : static_cast<std::size_t>(counters_[site.turn]);
    for (std::size_t n = 0; n < site.arms.size(); ++n) {
      const auto k = n < site.live ? (turn + n) % site.live : n;
      const auto& arm = site.arms[k];
      if (counters_[arm.wins] >= arm.limit) continue;
      auto left = arm.take;
      std::vector<bool> chosen;
      for (const auto c : arm.channels) {
        const bool yes = left > 0 && !channels_[c].queue.empty();
        left -= yes;
        chosen.push_back(yes);
      }
      if (left > 0) continue;
      Taken taken(arm.channels.size());
      for (std::size_t j = 0; j < chosen.size(); ++j) {
        if (!chosen[j]) continue;
        auto& queue = channels_[arm.channels[j]].queue;
        taken[j] = queue.front();
        queue.pop_front();
      }
      if (k < site.live) { ++counters_[arm.wins]; counters_[site.turn] = k + 1; }
      site.winner.emplace(k, std::move(taken));
      return;
    }
  }

  Code helper(const std::string& text, Vars vars) {
    if (helpers_.size() >= 1024) fail("LIMIT", "lowering exceeds 1024 helpers");
    if (vars.size() > 8) fail("LIMIT", "conditional captures more than 8 values");
    const auto list = [&](const std::string& prefix) {
      std::string out;
      for (const auto v : vars) out += (out.empty() ? "" : ", ") + prefix + "s" + std::to_string(v);
      return out;
    };
    const auto h = "h" + std::to_string(helpers_.size());
    helpers_.push_back("fnc " + h + "(" + list("int ") + "): int {\n" + text + "}\n");
    auto call = h + "(" + list("") + ")";
    return {std::move(call), std::move(vars)};
  }
  Code share(const Code& c) {
    return c.text.find(' ') == std::string::npos || c.text[0] == 'h' ? c : helper("  return " + c.text + ";\n", c.vars);
  }
  Code branch(const Code& l, const std::string& op, const Code& r, const Code& yes, const Code& no) {
    return helper("  if " + l.text + " " + op + " " + r.text + " do return " + yes.text + "; fi\n  return " + no.text + ";\n",
                  join(join(l.vars, r.vars), join(yes.vars, no.vars)));
  }
  Code choose(const Expr& e, const Taken& taken, Code yes, Code no) {
    switch (e->op) {
      case Op::Flag: return e->flag ? yes : no;
      case Op::Selected: return taken[e->id] ? yes : no;
      case Op::Not: return choose(e->a, taken, no, yes);
      case Op::And: {
        no = share(no);
        const auto inner = choose(e->b, taken, yes, no);
        return choose(e->a, taken, inner, no);
      }
      case Op::Or: {
        yes = share(yes);
        const auto inner = choose(e->b, taken, yes, no);
        return choose(e->a, taken, yes, inner);
      }
      case Op::If: {
        yes = share(yes);
        no = share(no);
        const auto then = choose(e->a, taken, yes, no);
        const auto other = choose(e->b, taken, yes, no);
        return choose(e->c, taken, then, other);
      }
      case Op::Compare: {
        const auto l = value(e->a, taken);
        const auto r = value(e->b, taken);
        if (e->text == "!=") return branch(l, "==", r, no, yes);
        if (e->text == "<=") return branch(l, ">", r, no, yes);
        if (e->text == ">=") return branch(l, "<", r, no, yes);
        return branch(l, e->text, r, yes, no);
      }
      default: return branch(value(e, taken), "==", {"1", {}}, yes, no);
    }
  }
  Code value(const Expr& e, const Taken& taken) {
    const auto held = [](std::size_t id) { return Code{"s" + std::to_string(id), {id}}; };
    switch (e->op) {
      case Op::Lit: return {literal(std::stoll(e->text)), {}};
      case Op::Local: return held(e->id);
      case Op::Input: return taken[e->id] ? held(*taken[e->id]) : Code{"0", {}};
      case Op::Neg: {
        auto a = value(e->a, taken);
        return {"(0 - " + a.text + ")", std::move(a.vars)};
      }
      case Op::Arith: {
        const auto a = value(e->a, taken);
        const auto b = value(e->b, taken);
        // A left operand of the same precedence needs no parentheses of its own, so a
        // long sum stays shallow.
        const bool chain = e->a->op == Op::Arith && (e->a->text == "*") == (e->text == "*");
        const auto left = chain ? a.text.substr(1, a.text.size() - 2) : a.text;
        return {"(" + left + " " + e->text + " " + b.text + ")", join(a.vars, b.vars)};
      }
      case Op::If: {
        const auto a = value(e->a, taken);
        const auto b = value(e->b, taken);
        return choose(e->c, taken, a, b);
      }
      default: return choose(e, taken, {"1", {}}, {"0", {}});
    }
  }
  // What `e` computes, with a bool as 0 or 1, or empty when it overflows. Only
  // loop exits and ranges use this. The guest still computes every value.
  std::optional<std::int64_t> evaluate(const Expr& e, const Taken& taken) const {
    switch (e->op) {
      case Op::Lit: return std::stoll(e->text);
      case Op::Flag: return e->flag;
      case Op::Local: return known_[e->id];
      case Op::Input: return taken[e->id] ? known_[*taken[e->id]] : 0;
      case Op::Selected: return taken[e->id].has_value();
      case Op::If: {
        const auto c = evaluate(e->c, taken);
        return c ? evaluate(*c ? e->a : e->b, taken) : c;
      }
      default: break;
    }
    const auto a = evaluate(e->a, taken);
    if (!a) return a;
    if (e->op == Op::Not) return !*a;
    if (e->op == Op::Neg) return calculate('-', 0, *a);
    if ((e->op == Op::And && !*a) || (e->op == Op::Or && *a)) return a;
    const auto b = evaluate(e->b, taken);
    if (!b || e->op == Op::And || e->op == Op::Or) return b;
    if (e->op == Op::Arith) return calculate(e->text[0], *a, *b);
    if (e->text == "==") return *a == *b;
    if (e->text == "!=") return *a != *b;
    if (e->text == "<=") return *a <= *b;
    if (e->text == ">=") return *a >= *b;
    return e->text == "<" ? *a < *b : *a > *b;
  }
  Typed lower(const Expr& e, const Taken& taken, Ty type) {
    if (dry_) return {{"0", {}}, {}, type};
    return {value(e, taken), evaluate(e, taken), type};
  }
  std::size_t store(const Typed& v) {
    if (dry_) return 0;
    body_.push_back("  val int s" + std::to_string(values_) + " = " + v.code.text + ";\n");
    known_.push_back(v.known);
    return values_++;
  }

  Typed initializer() {
    if (!is("await")) {
      const auto e = expr();
      return lower(e, {}, type_of(e));
    }
    const auto at = at_++;
    std::size_t id;
    if (is("select")) {
      id = select();
    } else {
      const auto from = at_;
      const auto n = name();
      const auto s = slots_.find(n);
      if (s == slots_.end()) fail_at(from, "SCOPE", "unknown name " + n);
      if (s->second.holds != Holds::Future) fail_at(from, "TYPE", n + " is not a Future");
      if (s->second.nest != loops_.size()) fail_at(from, "SCOPE", n + " would be awaited on every pass of this loop");
      if (s->second.used) fail_at(from, "SCOPE", n + " was already awaited");
      s->second.used = true;
      id = s->second.id;
    }
    const auto& site = sites_[id];
    if (dry_) return lower({}, {}, site.type);
    if (!site.winner && std::all_of(site.arms.begin(), site.arms.end(), [&](const Arm& arm) { return counters_[arm.wins] >= arm.limit; }))
      fail_at(at, "EXHAUSTED", std::any_of(site.arms.begin(), site.arms.end(), [](const Arm& arm) { return arm.limit == 0; })
        ? "every arm of this select has a false guard or has reached its limit" : "every arm of this select has reached its limit");
    if (!site.winner) fail_at(at, "NEVER_READY", "no arm of this select can ever commit");
    return lower(site.arms[site.winner->first].body, site.winner->second, site.type);
  }
  std::string fresh() {
    const auto at = at_;
    auto n = name();
    if (slots_.count(n)) fail_at(at, "SCOPE", n + " is already declared");
    return n;
  }
  void bind(const std::string& n, const Slot& slot) {
    slots_.emplace(n, slot);
    names_.push_back(n);
  }
  // Every Future declared since `from` must have been awaited.
  void settled(std::size_t from) const {
    for (auto i = from; i < names_.size(); ++i) {
      const auto& s = slots_.at(names_[i]);
      if (s.holds == Holds::Future && !s.used) raise("UNUSED_FUTURE", "this Future is never awaited", s.line, s.col);
    }
  }
  void declare() {
    const bool constant = eat("const");
    const bool writable = !constant || eat("mut");
    const bool mut = !constant && !eat("val");
    if (mut) need("let");
    if (is("Channel")) {
      if (!writable) fail("TYPE", "a Channel binds with val");
      ++at_;
      const auto type = type_argument();
      const auto n = fresh();
      for (const auto* w : {"=", "Channel", ".", "new"}) need(w);
      const auto at = at_;
      expect_type(at + 1, type_argument(), type);
      need("(");
      if (token().text == "0") fail("UNSUPPORTED", "unbuffered channels are not in this profile");
      const auto capacity = static_cast<std::size_t>(number(256, "LIMIT"));
      need(")");
      bind(n, Slot{Holds::Channel, channels_.size()});
      channels_.push_back({type, capacity, {}});
      return;
    }
    std::optional<Ty> declared;
    const bool future = eat("Future");
    if (future) { if (is("<")) declared = type_argument(); }
    else declared = try_type();
    const auto line = token().line, col = token().col;
    const auto n = fresh();
    if (!declared && !future && eat(":")) declared = scalar_type();
    need("=");
    if (any({"nb", "try", "do"})) wait_mode();
    const auto from = at_;
    if (is("select") && (future || !declared)) {
      const auto id = select();
      if (declared) expect_type(from, sites_[id].type, *declared);
      bind(n, Slot{Holds::Future, id, Ty::Int, false, line, col, loops_.size()});
      return;
    }
    if (future) fail("TYPE", "a Future is initialized by select");
    if (is("select")) fail("TYPE", "select yields a Future, use await select");
    const auto v = initializer();
    if (declared) expect_type(from, v.type, *declared);
    bind(n, Slot{Holds::Value, store(v), v.type, false, 0, 0, 0, mut});
  }
  [[noreturn]] void wait_mode() const {
    if (is("nb")) fail("SYNTAX", "nb select is retired, use select or await select");
    fail("UNSUPPORTED", "try select and do select are not in this profile");
  }
  // `++` or `--`, as the operator it applies.
  std::string counting() { return pair("+", "+") ? "+" : pair("-", "-") ? "-" : ""; }
  void assign() {
    auto by = counting();
    const auto at = at_;
    const auto n = name();
    const auto s = slots_.find(n);
    if (s == slots_.end()) fail_at(at, "SCOPE", "unknown name " + n);
    auto& slot = s->second;
    if (!slot.mut) fail_at(at, "TYPE", n + " is not a let value");
    if (by.empty()) by = counting();
    Typed v;
    if (by.empty() && pair("<", "-")) {
      const auto from = at_;
      v = initializer();
      expect_type(from, v.type, slot.type);
    } else {
      expect_type(at, slot.type, Ty::Int);
      auto right = node(Op::Lit, {}, {}, "1");
      if (by.empty()) {
        for (const auto* op : {"+", "-", "*"})
          if (by.empty() && pair(op, "=")) by = op;
        if (by.empty()) fail("SYNTAX", "set needs <-, +=, -=, *=, ++ or --");
        const auto from = at_;
        const auto given = initializer();
        expect_type(from, given.type, Ty::Int);
        right = leaf(Op::Local, store(given), Ty::Int);
      }
      v = lower(node(Op::Arith, leaf(Op::Local, slot.id, Ty::Int), right, by), {}, Ty::Int);
    }
    const auto id = store(v);
    if (!dry_) slot.id = id;
  }

  // The value a loop depends on. A dry pass only checks, so any value will do.
  std::int64_t decide(std::size_t at, const Expr& e, const std::string& problem = "loop cannot be followed") const {
    if (dry_) return 0;
    const auto n = evaluate(e, {});
    if (!n) fail_at(at, "UNSUPPORTED", "this value overflows, so the " + problem);
    return *n;
  }
  std::int64_t bound() {
    const auto at = at_;
    const auto e = expr();
    expect_type(at, type_of(e), Ty::Int);
    return decide(at, e);
  }
  void step() {
    if (!dry_ && ++steps_ > 256) fail("LIMIT", loops_.empty() ? "main exceeds 256 statements" : "loops run more than 256 statements");
  }
  // A loop is checked once without effects, then followed pass by pass.
  void loop() {
    enter();
    const auto word = token().text;
    const auto dry = dry_;
    const auto sites = sites_.size();
    ++at_;
    std::string n;
    std::int64_t low = 0, high = 0;
    bool more = true;
    if (word == "for") {
      if (token().kind != Kind::Word || !next_is(1, "in")) fail("UNSUPPORTED", "only for name in start..end is in this profile");
      n = fresh();
      ++at_;
      low = bound();
      if (!pair(".", ".")) fail("SYNTAX", "expected ..");
      const bool inclusive = eat("=");
      high = bound();
      more = inclusive ? low <= high : low < high;
      if (more && !inclusive) --high;
    }
    const auto start = at_;
    dry_ = true;
    loops_.push_back({names_.size(), {}});
    pass(start, word, n, low);
    loops_.pop_back();
    sites_.erase(sites_.begin() + static_cast<std::ptrdiff_t>(sites), sites_.end());
    dry_ = dry;
    const auto after = at_;
    if (word == "loop" && is("while")) fail("UNSUPPORTED", "loop with a trailing while is not in this profile, end the loop with ;");
    if (!dry) {
      loops_.push_back({names_.size(), {}});
      while (more && pass(start, word, n, low)) {
        more = word != "for" || low < high;
        if (more && word == "for") ++low;
      }
      loops_.pop_back();
    }
    at_ = after;
    --depth_;
  }
  // One pass through a loop. False when the loop ends here.
  bool pass(std::size_t start, const std::string& word, const std::string& n, std::int64_t number) {
    at_ = start;
    step();
    operators_ = 0;
    if (word == "while") {
      const auto c = condition();
      if (!decide(start, c) && !dry_) return false;
    }
    const bool open = eat("do"), braced = eat("{");
    if (!open && !braced) need("{");
    const auto from = loops_.back().from;
    if (!n.empty()) bind(n, Slot{Holds::Value, store({{literal(number), {}}, number, Ty::Int})});
    auto exit = Exit::None;
    while (exit == Exit::None && !(braced ? is("}") : any({"end", "done"}))) exit = statement();
    at_ += exit == Exit::None;
    settled(from);
    for (; names_.size() > from; names_.pop_back()) slots_.erase(names_.back());
    return exit != Exit::Break;
  }
  // `break;` or `continue;`, when this pass takes it.
  Exit leave(bool taken, bool in_if = false) {
    const auto exit = is("break") ? Exit::Break : Exit::Continue;
    if (loops_.empty()) fail("SYNTAX", token().text + " outside a loop");
    ++at_;
    if (in_if) last_semicolon();
    else need(";");
    settled(loops_.back().from);
    return taken && !dry_ ? exit : Exit::None;
  }
  // Runs one statement and its separator.
  Exit statement() {
    step();
    operators_ = 0;
    if (any({"loop", "while", "for"})) { loop(); eat(";"); return Exit::None; }
    if (any({"break", "continue"})) return leave(true);
    if (is("if") || (is("do") && next_is(1, "if"))) {
      const bool prefix = eat("do");
      const auto from = ++at_;
      const auto c = condition();
      const std::string close = eat("{") ? "}" : "fi";
      if (close == "fi") opener(prefix);
      if (!any({"break", "continue"})) fail("UNSUPPORTED", "a statement if can only break or continue in this profile");
      const auto exit = leave(decide(from, c) != 0, true);
      need(close);
      eat(";");
      return exit;
    }
    if (!loops_.empty() && any({"return", "^"})) fail("UNSUPPORTED", "return inside a loop is not in this profile, use break");
    simple();
    need(";");
    return Exit::None;
  }
  void simple() {
    if (eat("set")) return assign();
    if (any({"val", "const", "let"})) return declare();
    if (is("await")) { store(initializer()); return; }
    if (is("select")) fail("UNUSED_FUTURE", "bind this Future or use await select");
    if (any({"nb", "try", "do"})) wait_mode();
    const auto at = at_;
    std::size_t id = 0;
    if (eat("writech")) { id = channel(); need(","); }
    else if (next_is(1, "<<")) { id = channel(); ++at_; }
    else fail("SYNTAX", "expected a declaration, write, await or return");
    const auto from = at_;
    const auto e = expr();
    expect_type(from, type_of(e), channels_[id].type);
    if (dry_) return;
    if (channels_[id].queue.size() >= channels_[id].capacity)
      fail_at(at, "WOULD_BLOCK", "this write can never complete, the channel is full");
    channels_[id].queue.push_back(store(lower(e, {}, type_of(e))));
    for (auto& site : sites_) commit(site);
  }
};

}  // namespace detail

// Check `source` and lower it to scalar Atto, or throw Error.
inline std::string lower(std::string_view source) { return detail::Compiler(source).program(); }

}  // namespace atto::select_arms_v1
