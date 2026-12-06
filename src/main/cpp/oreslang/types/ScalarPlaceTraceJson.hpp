#pragma once
#include "oreslang/types/StraightLineSourceMir.hpp"
#include <locale>
#include <sstream>

namespace oreslang::native_mir {
// Read-only source validity report. No physical allocation, transfer,
// destructor, optimizer, or guest execution evidence is emitted.
inline std::optional<std::string> export_scalar_place_trace(
        const Program& program, const Function& function) {
    const auto trace = build_checked_straight_line_trace(program, function);
    if (!trace) return std::nullopt;
    if (!trace->supported_source_effects_complete ||
            trace->full_loan_use_coverage || trace->optimized_code_verified ||
            trace->guest_verified || trace->graph.blocks.size() != 1 ||
            !trace->graph.blocks[0].successors.empty() ||
            !trace->compilation_unit_id || !trace->source_function_id)
        throw std::runtime_error("unexpected scalar-place source trace profile");
    const auto valid_place = [](const std::string& name) {
        if (name.empty() || name.size() > 128) return false;
        bool first = true;
        for (const unsigned char c : name) {
            if (c == '.' && !first) { first = true; continue; }
            const bool alpha = (c >= 'A' && c <= 'Z') ||
                (c >= 'a' && c <= 'z') || c == '_';
            if (!alpha && (first || c < '0' || c > '9')) return false;
            first = false;
        }
        return !first;
    };
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "{\"version\":\"atto-scalar-place-trace-v1-experimental\","
           "\"evidence\":\"SOURCE_VALIDITY_ONLY\","
           "\"unit\":\"" << trace->compilation_unit_id
        << "\",\"routine\":\"" << trace->source_function_id
        << "\",\"places\":[";
    bool comma = false;
    for (const auto& item : trace->graph.entry) {
        if (!valid_place(item.first) ||
                !(item.second == ownership::PlaceState(ownership::kUninitialized)))
            return std::nullopt;
        if (comma) out << ',';
        comma = true;
        out << '"' << item.first << '"';
    }
    if (!comma || trace->graph.entry.size() > 192 || trace->steps.size() > 512)
        return std::nullopt;
    out << "],\"steps\":[";
    comma = false;
    using Kind = ownership::Operation::Kind;
    for (const auto& step : trace->steps) {
        const auto& op = step.operation;
        const char* kind = nullptr;
        switch (op.kind) {
            case Kind::Initialize: kind = "initialize"; break;
            case Kind::Read: kind = "read"; break;
            case Kind::Move: kind = "move_out"; break;
            case Kind::WriteOwned: kind = "write_owned"; break;
            case Kind::Reinitialize: kind = "reinitialize"; break;
            default: return std::nullopt;
        }
        if (!trace->graph.entry.count(op.place) || op.loan_id ||
                ((op.kind == Kind::Reinitialize) != op.write_id.has_value()) ||
                (op.write_id && !*op.write_id))
            return std::nullopt;
        const char* phase = step.phase == SourcePhase::Local ? "local" :
            step.phase == SourcePhase::Statement ? "statement" : "result";
        if (comma) out << ',';
        comma = true;
        out << "{\"op\":\"" << kind << "\",\"place\":\"" << op.place
            << "\",\"phase\":\"" << phase << "\",\"ordinal\":"
            << step.ordinal << ",\"offset\":" << step.source_offset
            << ",\"node\":\"" << step.statement_node_id << "\",\"write\":";
        if (op.write_id) out << '"' << *op.write_id << '"';
        else out << "null";
        out << '}';
    }
    out << "]}\n";
    return out.str();
}
} // namespace oreslang::native_mir
