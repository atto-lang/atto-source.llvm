#pragma once
#include "FiniteOntologyIr.hpp"
#include <algorithm>
#include <new>
#include <string>

namespace atto::ontology {
using Tuple = std::vector<std::string>;
struct ClosureResult {
  Status status;
  std::vector<Tuple> facts;
  std::size_t work;
};
namespace inference_detail {
struct Exhausted {};
struct Rule { Fields head; std::vector<Fields> body; };
using Database = std::map<Text, std::set<Fields>>;
struct Run {
  std::size_t max_facts, max_work, count = 0, work = 0;
  Database db;
  void charge() { if (work == max_work) throw Exhausted{}; ++work; }
  bool insert(Fields row) {
    charge();
    auto& rows = db.at(row.at(0));
    if (rows.count(row)) return false;
    if (count == max_facts) throw Exhausted{};
    rows.insert(std::move(row)); ++count; return true;
  }
  bool join(const Rule& rule, std::size_t depth, const Types& env, const Database& snapshot) {
    charge();
    if (depth == rule.body.size()) {
      Fields head = rule.head;
      for (auto& term : head) if (variable(term)) term = env.at(term);
      return insert(std::move(head));
    }
    bool changed = false;
    const auto& terms = rule.body[depth];
    for (const auto& row : snapshot.at(terms[0])) {
      charge();
      Types next = env;
      bool match = true;
      for (std::size_t i = 1; i < terms.size(); ++i) {
        if (variable(terms[i])) {
          auto p = next.emplace(terms[i], row[i]);
          if (!p.second && p.first->second != row[i]) { match = false; break; }
        } else if (terms[i] != row[i]) { match = false; break; }
      }
      if (match) changed |= join(rule, depth + 1, next, snapshot);
    }
    return changed;
  }
};
} // namespace inference_detail
// Host only: caller supplies readable, stable input for the copy. Work counts
// logical operations, not CPU cycles or physical memory. No authority implied.
inline ClosureResult evaluate(Text input, std::size_t max_facts = 4096,
                              std::size_t max_work = 1000000) {
  using namespace inference_detail;
  if (max_facts > 4096 || max_work > 1000000) return {Status::invalid, {}, 0};
  if (input.size() > 65536) return {Status::indeterminate, {}, 0};
  try {
    const std::string bytes(input);
    auto status = check(bytes);
    if (status != Status::complete) return {status, {}, 0};
    Run run{max_facts, max_work, 0, 0, {}};
    std::vector<Rule> rules;
    auto lines = split(bytes, '\n');
    for (std::size_t i = 1; i + 1 < lines.size(); ++i) {
      auto f = split(lines[i], '|');
      if (f[0] == "R") run.db.emplace(f[1], std::set<Fields>{});
      if (f[0] == "F") run.insert(Fields(f.begin()+1, f.end()));
      if (f[0] == "Q") {
        Rule rule{split(f[2], ','), {}};
        for (std::size_t j = 3; j < f.size(); ++j) rule.body.push_back(split(f[j], ','));
        rules.push_back(std::move(rule));
      }
    }
    bool changed;
    do {
      run.charge(); changed = false;
      Database snapshot;
      for (const auto& entry : run.db) {
        run.charge();
        auto& rows = snapshot[entry.first];
        for (const auto& row : entry.second) { run.charge(); rows.insert(row); }
      }
      for (const auto& rule : rules) { run.charge(); changed |= run.join(rule, 0, {}, snapshot); }
    } while (changed);
    std::vector<Tuple> facts;
    for (const auto& entry : run.db) for (const auto& row : entry.second) {
      run.charge();
      facts.emplace_back(row.begin(), row.end());
    }
    std::sort(facts.begin(), facts.end());
    return {Status::complete, std::move(facts), run.work};
  } catch (const Exhausted&) { return {Status::indeterminate, {}, 0}; }
    catch (const std::bad_alloc&) { return {Status::indeterminate, {}, 0}; }
}
} // namespace atto::ontology
