#pragma once
#include "FiniteOntologyIr.hpp"
#include <new>
#include <string>

namespace atto::ontology {
struct CertificateResult {
  Status status;
  std::vector<std::vector<std::string>> facts;
  std::size_t work;
};
namespace certificate_detail {
struct Exhausted {};
struct Rule { Fields head; std::vector<Fields> body; Types variables; };
struct Run {
  std::size_t work = 0, limit;
  std::set<Fields> known;
  std::map<Text, Fields> domains;
  void charge() { if (work == limit) throw Exhausted{}; ++work; }
  static Fields ground(const Fields& terms, const Types& env) {
    Fields out = terms;
    for (auto& t : out) if (variable(t)) t = env.at(t);
    return out;
  }
  bool enabled(const Rule& r, const Types& env) const {
    for (const auto& terms : r.body) if (!known.count(ground(terms, env))) return false;
    return true;
  }
  bool saturated(const Rule& r, Types& env, Types::const_iterator v) {
    charge();
    if (v == r.variables.end()) return !enabled(r, env) || known.count(ground(r.head, env));
    auto domain = domains.find(v->second);
    if (domain == domains.end()) return true;
    auto next = v; ++next;
    for (Text value : domain->second) {
      env[v->first] = value;
      if (!saturated(r, env, next)) return false;
    }
    env.erase(v->first);
    return true;
  }
};
} // namespace certificate_detail

// Relative proof only: caller supplies stable readable input for both copies.
// No source trust, signed receipt, physical resource guarantee or authority.
inline CertificateResult verify_trace(Text program, Text certificate,
    std::size_t max_facts = 4096, std::size_t max_work = 1000000) {
  using namespace certificate_detail;
  const auto fail = [](Status s) { return CertificateResult{s, {}, 0}; };
  if (max_facts > 4096 || max_work > 1000000) return fail(Status::invalid);
  if (program.size() > 65536 || certificate.size() > 262144) return fail(Status::indeterminate);
  try {
    const std::string bytes(program), proof(certificate);
    auto status = check(bytes);
    if (status != Status::complete) return fail(status);
    for (char c : proof) if (c != '\n' && (c < 33 || c > 126)) return fail(Status::invalid);
    auto steps = split(proof, '\n');
    if (steps.size() < 2 || steps.front() != "ATTO-ONTOLOGY-TRACE/1" || !steps.back().empty()) return fail(Status::invalid);
    if (steps.size() - 2 > 4096) return fail(Status::indeterminate);
    Run run{0, max_work, {}, {}};
    Types constants;
    Relations relations;
    std::map<Text, Rule> rules;
    const auto lines = split(bytes, '\n');
    for (std::size_t i = 1; i + 1 < lines.size(); ++i) {
      auto f = split(lines[i], '|');
      if (f[0] == "C") { run.charge(); constants.emplace(f[1], f[2]); run.domains[f[2]].push_back(f[1]); }
      if (f[0] == "R") relations.emplace(f[1], Fields(f.begin()+2, f.end()));
      if (f[0] == "F") {
        run.charge(); if (run.known.size() >= max_facts) return fail(Status::indeterminate);
        run.known.emplace(f.begin()+1, f.end());
      }
      if (f[0] == "Q") {
        run.charge(); Rule r{split(f[2], ','), {}, {}};
        for (std::size_t j = 3; j < f.size(); ++j) {
          auto terms = split(f[j], ','); const auto& sig = relations.at(terms[0]);
          for (std::size_t k = 1; k < terms.size(); ++k)
            if (variable(terms[k])) r.variables.emplace(terms[k], sig[k-1]);
          r.body.push_back(std::move(terms));
        }
        rules.emplace(f[1], std::move(r));
      }
    }
    for (std::size_t i = 1; i + 1 < steps.size(); ++i) {
      run.charge(); if (steps[i].size() > 4226) return fail(Status::invalid);
      const auto f = split(steps[i], '|');
      if (f.size() < 2 || f[0] != "P") return fail(Status::invalid);
      auto entry = rules.find(f[1]);
      if (entry == rules.end() || f.size() != entry->second.variables.size() + 2) return fail(Status::invalid);
      const auto& r = entry->second;
      Types env; std::size_t j = 2;
      for (const auto& v : r.variables) {
        run.charge(); auto c = constants.find(f[j]);
        if (c == constants.end() || c->second != v.second) return fail(Status::invalid);
        env.emplace(v.first, f[j++]);
      }
      if (!run.enabled(r, env)) return fail(Status::invalid);
      auto fact = Run::ground(r.head, env);
      if (run.known.count(fact)) return fail(Status::invalid);
      if (run.known.size() >= max_facts) return fail(Status::indeterminate);
      run.known.insert(std::move(fact));
    }
    // Independent Cartesian grounding, never the inference engine's join code.
    for (const auto& entry : rules) {
      run.charge(); Types env;
      if (!run.saturated(entry.second, env, entry.second.variables.begin())) return fail(Status::invalid);
    }
    std::vector<std::vector<std::string>> facts;
    for (const auto& fact : run.known) { run.charge(); facts.emplace_back(fact.begin(), fact.end()); }
    return {Status::complete, std::move(facts), run.work};
  } catch (const Exhausted&) { return fail(Status::indeterminate); }
    catch (const std::bad_alloc&) { return fail(Status::indeterminate); }
}
} // namespace atto::ontology
