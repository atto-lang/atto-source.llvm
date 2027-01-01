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
  std::string text;  // literal, or the arithmetic or comparison operator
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
struct Arm { std::vector<std::size_t> channels; std::size_t take; Expr body; };
struct Site { std::vector<Arm> arms; Ty type; std::optional<std::pair<std::size_t, Taken>> winner; };
enum class Holds { Value, Channel, Future };
struct Slot { Holds holds; std::size_t id; Ty type = Ty::Int; bool used = false; std::size_t line = 0, col = 0; };
struct Input { std::string name; Ty type; };
struct Scope { std::vector<Input> inputs; bool partial; Vars proven; };
struct Code { std::string text; Vars vars; };

class Compiler {
 public:
  explicit Compiler(std::string_view source) : tokens_(lex(source)) {}

  std::string program() {
    eat("pub");
    if (!eat("susp")) need("suspends");
    for (const auto* w : {"fnc", "main", "(", ")", ":"}) need(w);
    if (!(eat("int") || eat("i64") || eat("int64"))) fail("TYPE", "main returns int");
    need("{");
    for (std::size_t count = 1; !is("return") && !is("^"); ++count) {
      if (count > 256) fail("LIMIT", "main exceeds 256 statements");
      statement();
      need(";");
    }
    ++at_;
    operators_ = 0;
    const auto from = at_;
    const auto [code, type] = initializer();
    expect_type(from, type, Ty::Int);
    need(";");
    need("}");
    if (token().kind != Kind::End) fail("SYNTAX", "expected the end of the file");
    if (sites_.empty()) fail("SYNTAX", "main has no select");
    std::optional<std::pair<std::size_t, std::size_t>> unused;
    for (const auto& [name, s] : slots_)
      if (s.holds == Holds::Future && !s.used && (!unused || std::pair(s.line, s.col) < *unused)) unused = {s.line, s.col};
    if (unused) raise("UNUSED_FUTURE", "this Future is never awaited", unused->first, unused->second);
    std::string out;
    for (const auto& h : helpers_) out += h;
    out += "pub fnc main(): int {\n";
    for (const auto& b : body_) out += b;
    return out + "  return " + code.text + ";\n}\n";
  }

 private:
  std::vector<Token> tokens_;
  std::size_t at_ = 0, depth_ = 0, operators_ = 0, values_ = 0;
  std::map<std::string, Slot, std::less<>> slots_;
  std::vector<Channel> channels_;
  std::vector<Site> sites_;
  std::optional<Scope> scope_;
  std::vector<std::string> helpers_, body_;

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
  void need(std::string_view text) { if (!eat(text)) fail("SYNTAX", "expected " + std::string(text)); }
  std::string name() {
    static const std::set<std::string, std::less<>> reserved{
        "pub", "susp", "suspends", "fnc", "int", "i64", "int64", "bool", "if", "then", "else", "fi", "true", "false",
        "val", "let", "const", "mut", "select", "await", "writech", "readch", "return", "nb", "try", "do", "Channel",
        "Future", "over", "end", "default"};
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
  Expr comparison() {
    const auto start = at_;
    const auto left = sum();
    for (const std::string op : {"==", "!=", "<=", ">=", "<", ">"}) {
      if (!is(op)) continue;
      operation();
      const auto from = at_;
      const auto right = sum();
      if (op != "==" && op != "!=") expect_type(start, type_of(left), Ty::Int);
      expect_type(from, type_of(right), type_of(left));
      if (any({"==", "!=", "<=", ">=", "<", ">"})) fail("SYNTAX", "comparisons do not chain");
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
        e = node(Op::Lit, {}, {}, n == 0 ? "0" : n > kMax ? "(0 - 9223372036854775807 - 1)" : "(0 - " + std::to_string(n) + ")");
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
    if (eat("(")) { auto e = expr(); need(")"); return e; }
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
  Expr block() {
    enter();
    Expr e;
    if (eat("return") || eat("^")) {
      e = expr();
      need(";");
    } else if (eat("if")) {
      const auto c = condition();
      need("then");
      auto saved = assume(c, true);
      const auto a = block();
      restore(saved);
      const bool has_else = eat("else");
      if (!has_else) need("fi");
      saved = assume(c, false);
      const auto from = at_;
      const auto b = block();
      restore(saved);
      expect_type(from, type_of(b), type_of(a));
      if (has_else) need("fi");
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
  // Empty without a combination, otherwise the count to take; 0 means all.
  std::optional<std::size_t> policies(bool once) {
    std::optional<std::size_t> group;
    if (!eat("<")) return group;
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
      std::uint64_t n = 0;
      if (one_of({"quorum", "limit", "count", "rl", "burst"})) {
        need("=");
        n = number(2147483647, "POLICY");
        if (n == 0) fail_at(at, "POLICY", key + " must be positive");
      } else if (one_of({"per", "cooldown"})) {
        need("=");
        n = duration();
      } else if (key == "guard") {
        fail_at(at, "UNSUPPORTED", "guard policies are not in this profile");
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
    return group;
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
    if (!eat("first")) eat("fair");
    const std::string close = eat("over") ? "end" : "}";
    if (close == "}") need("{");
    Site site{{}, Ty::Int, {}};
    bool fallback = false;
    std::size_t endpoints = 0;
    while (!is(close)) {
      if (fallback) fail("SYNTAX", "default must be the last arm");
      const auto at = at_;
      if (site.arms.size() >= 64) fail("LIMIT", "select exceeds 64 arms");
      Arm arm{{}, 0, {}};
      std::vector<Input> inputs;
      bool partial = false;
      if (eat("default")) {
        eat(":");
        fallback = true;
      } else {
        const bool once = is("once");
        if (!any({"case", "when", "upon", "ready", "once"})) fail("SYNTAX", "expected case, when, upon, ready, once or default");
        ++at_;
        const auto group = policies(once);
        if (!group && is("(")) fail("GROUP", "a combination needs all, any or quorum=N");
        if (group) need("(");
        do {
          const auto [from, id] = receive(inputs);
          if (std::find(arm.channels.begin(), arm.channels.end(), id) != arm.channels.end())
            fail_at(from, "GROUP", "a combination cannot repeat a channel");
          arm.channels.push_back(id);
          ++endpoints;
          if (arm.channels.size() > 16) fail_at(from, "LIMIT", "combination exceeds 16 inputs");
          if (endpoints > 256) fail_at(from, "LIMIT", "select exceeds 256 inputs");
        } while (group && eat(","));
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
      site.arms.push_back(std::move(arm));
      const bool ended = tokens_[at_ - 1].text == "}";
      if (!eat(";") && !eat(",") && !ended && !is(close)) fail("SYNTAX", "expected ; or , between arms");
    }
    ++at_;
    if (site.arms.empty()) fail_at(start, "SYNTAX", "select needs at least one arm");
    site.type = *result;
    sites_.push_back(std::move(site));
    commit(sites_.back());
    return sites_.size() - 1;
  }
  void commit(Site& site) {
    if (site.winner) return;
    for (std::size_t k = 0; k < site.arms.size(); ++k) {
      const auto& arm = site.arms[k];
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
    return helper("  if " + l.text + " " + op + " " + r.text + " then return " + yes.text + "; fi\n  return " + no.text + ";\n",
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
      case Op::Lit: return {e->text, {}};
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
  std::size_t store(const Code& code) {
    body_.push_back("  val int s" + std::to_string(values_) + " = " + code.text + ";\n");
    return values_++;
  }

  std::pair<Code, Ty> initializer() {
    if (!is("await")) {
      const auto e = expr();
      return {value(e, {}), type_of(e)};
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
      if (s->second.used) fail_at(from, "SCOPE", n + " was already awaited");
      s->second.used = true;
      id = s->second.id;
    }
    const auto& site = sites_[id];
    if (!site.winner) fail_at(at, "NEVER_READY", "no arm of this select can ever commit");
    return {value(site.arms[site.winner->first].body, site.winner->second), site.type};
  }
  std::string fresh() {
    const auto at = at_;
    auto n = name();
    if (slots_.count(n)) fail_at(at, "SCOPE", n + " is already declared");
    return n;
  }
  void declare() {
    const bool constant = eat("const");
    const bool writable = !constant || eat("mut");
    if (!constant && !eat("val")) need("let");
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
      slots_.emplace(n, Slot{Holds::Channel, channels_.size()});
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
      slots_.emplace(n, Slot{Holds::Future, id, Ty::Int, false, line, col});
      return;
    }
    if (future) fail("TYPE", "a Future is initialized by select");
    if (is("select")) fail("TYPE", "select yields a Future, use await select");
    const auto [code, type] = initializer();
    if (declared) expect_type(from, type, *declared);
    slots_.emplace(n, Slot{Holds::Value, store(code), type});
  }
  [[noreturn]] void wait_mode() const {
    if (is("nb")) fail("SYNTAX", "nb select is retired, use select or await select");
    fail("UNSUPPORTED", "try select and do select are not in this profile");
  }
  void statement() {
    operators_ = 0;
    if (any({"val", "const", "let"})) return declare();
    if (is("await")) { store(initializer().first); return; }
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
    if (channels_[id].queue.size() >= channels_[id].capacity)
      fail_at(at, "WOULD_BLOCK", "this write can never complete, the channel is full");
    const auto code = value(e, {});
    channels_[id].queue.push_back(store(code));
    for (auto& site : sites_) commit(site);
  }
};

}  // namespace detail

// Check `source` and lower it to scalar Atto, or throw Error.
inline std::string lower(std::string_view source) { return detail::Compiler(source).program(); }

}  // namespace atto::select_arms_v1
