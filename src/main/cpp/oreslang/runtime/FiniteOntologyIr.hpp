#pragma once
#include <map>
#include <set>
#include <string_view>
#include <vector>

namespace atto::ontology {
enum class Status { complete, invalid, indeterminate };
using Text = std::string_view;
using Fields = std::vector<Text>;
inline Fields split(Text t, char sep) {
  Fields result;
  for (;;) {
    const auto pos = t.find(sep);
    result.push_back(t.substr(0, pos));
    if (pos == Text::npos) return result;
    t.remove_prefix(pos + 1);
  }
}
inline bool alpha(char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
inline bool digit(char c) { return c >= '0' && c <= '9'; }
inline bool id(Text t) {
  if (t.empty() || t.size() > 64 || (!alpha(t[0]) && !digit(t[0]))) return false;
  for (char c : t) if (!alpha(c) && !digit(c) && c != '.' && c != ':' && c != '-') return false;
  return true;
}
inline bool variable(Text t) {
  if (t.size() < 2 || t.size() > 64 || t[0] != '?' || !alpha(t[1])) return false;
  for (char c : t.substr(2)) if (!alpha(c) && !digit(c)) return false;
  return true;
}
using Types = std::map<Text, Text>;
using Relations = std::map<Text, Fields>;
inline bool atom(const Fields& a, const Types& constants, const Relations& relations,
                 Types& vars, bool head, bool ground) {
  if (a.empty()) return false;
  const auto r = relations.find(a[0]);
  if (r == relations.end() || a.size() - 1 != r->second.size()) return false;
  for (std::size_t i = 1; i < a.size(); ++i) {
    const auto t = a[i], expected = r->second[i - 1];
    if (!ground && variable(t)) {
      const auto v = vars.find(t);
      if (v == vars.end()) { if (head) return false; vars.emplace(t, expected); }
      else if (v->second != expected) return false;
    } else {
      const auto c = constants.find(t);
      if (c == constants.end() || c->second != expected) return false;
    }
  }
  return true;
}
// Host validation only. No partial document escapes; no authority is conferred.
// Caller owns and bounds input. Allocation failure must be handled as denial by caller.
inline Status check(Text bytes) {
  using S = Status;
  if (bytes.size() > 65536) return S::indeterminate;
  for (char c : bytes) if (c != '\n' && (c < 33 || c > 126)) return S::invalid;
  auto lines = split(bytes, '\n');
  if (lines.size() < 2 || lines.front() != "ATTO-ONTOLOGY-FINITE/1" || !lines.back().empty()) return S::invalid;
  if (lines.size() - 2 > 512) return S::indeterminate;
  Types constants;
  Relations relations;
  std::set<Text> rules;
  std::size_t section = 0;
  Text prior;
  for (std::size_t i = 1; i + 1 < lines.size(); ++i) {
    const auto line = lines[i];
    if (line.size() > 1024) return S::indeterminate;
    auto f = split(line, '|');
    const auto s = f[0].size() == 1 ? Text("CRFQ").find(f[0]) : Text::npos;
    if (s == Text::npos || s < section || (s == section && line <= prior)) return S::invalid;
    section = s; prior = line;
    for (auto field : f) if (field.empty()) return S::invalid;
    switch (f[0][0]) {
      case 'C':
        if (f.size() != 3 || !id(f[1]) || !id(f[2]) || !constants.emplace(f[1], f[2]).second) return S::invalid;
        break;
      case 'R':
        if (f.size() > 10) return S::indeterminate;
        if (f.size() < 2 || relations.count(f[1])) return S::invalid;
        for (std::size_t j = 1; j < f.size(); ++j) if (!id(f[j])) return S::invalid;
        relations.emplace(f[1], Fields(f.begin() + 2, f.end()));
        break;
      case 'F': {
        Types vars;
        if (f.size() < 2 || !atom(Fields(f.begin() + 1, f.end()), constants, relations, vars, false, true)) return S::invalid;
        break;
      }
      case 'Q': {
        if (f.size() > 11) return S::indeterminate;
        if (f.size() < 3 || !id(f[1]) || !rules.insert(f[1]).second) return S::invalid;
        Types vars;
        for (std::size_t j = 3; j < f.size(); ++j) if (!atom(split(f[j], ','), constants, relations, vars, false, false)) return S::invalid;
        if (!atom(split(f[2], ','), constants, relations, vars, true, false)) return S::invalid;
        break;
      }
      default: return S::invalid;
    }
  }
  return S::complete;
}
} // namespace atto::ontology
