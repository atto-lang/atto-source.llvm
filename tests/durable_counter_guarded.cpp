// c++ -std=c++20 -Isrc/main/cpp tests/durable_counter_guarded.cpp -o counter-test
#include "oreslang/backend/DurableCounterV1Guest.hpp"
#include "oreslang/backend/DurableScalarV1Guest.hpp"
#include <iostream>

static std::string replace(std::string text, std::string_view from, std::string_view to) {
    text.replace(text.find(from), from.size(), to);
    return text;
}

int main() {
    using oreslang::emit_durable_counter_v1_ir;
    const std::string source = R"(define durable actor Counter as
  state { let int count: 0; }
  receive(ActorMail<int> mail): void using state.write {
    self.handle_state(critical-write |s| -> { set s.count += mail.value; });
  }
end)";
    const auto expanded = replace(source, "+=", "<- s.count +");
    const auto broker = replace(replace(replace(expanded, "count: 0", "count = 0"),
        "): void using state.write", ") -> void"), "set s.count <-", "s.count =");
    const auto ir = emit_durable_counter_v1_ir(source);
    if (ir.empty() || ir != emit_durable_counter_v1_ir(expanded)
        || ir != emit_durable_counter_v1_ir(broker)) return 1;
    for (const auto& bad : {
        replace(source, " using state.write", ""), replace(source, "state.write", "state.read"),
        replace(source, "): void", ") -> void"), replace(source, "set ", ""),
        replace(source, "+=", "+ ="), replace(expanded, "<-", "< -"),
        replace(source, "critical-write", "critical-read"), replace(source, "s.count", "self.count"),
        replace(expanded, "s.count +", "s.balance +"), replace(source, "+=", "= s.count +")
    }) {
        try {
            (void)emit_durable_counter_v1_ir(bad);
            std::cerr << "unexpected acceptance: " << bad << '\n';
            return 1;
        } catch (const std::invalid_argument&) {}
    }
    using oreslang::emit_durable_scalar_v1_ir;
    const std::string block = "define durable actor Counter as state { let int count: 0; let int limit: 1000; } end";
    const auto schema = emit_durable_scalar_v1_ir(block);
    if (schema.empty() || schema != emit_durable_scalar_v1_ir(replace(replace(block, "count:", "count ="), "limit:", "limit ="))) return 1;
    for (const auto& bad : {replace(block, "limit", "count"), replace(block, "1000", "9223372036854775808"),
                            replace(block, "}", ""), replace(block, "1000", "load()")}) {
        try {
            (void)emit_durable_scalar_v1_ir(bad);
            return 1;
        } catch (const std::invalid_argument&) {}
    }
    std::cout << "Guarded Counter IR matches both existing spellings and rejects 10 invalid inputs\n";
}
