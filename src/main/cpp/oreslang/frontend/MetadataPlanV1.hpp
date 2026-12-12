#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace atto::metadata_v1 {
constexpr std::size_t cap = 16;
enum class Type : std::uint8_t { i64, boolean, string };
struct Slot { std::string_view name; Type type; bool has_default; };
struct Item { std::string_view name; Type type; };
enum class Status { ok, limit, schema, unknown, duplicate, type, missing };
struct Plan {
    Status status = Status::schema;
    std::size_t supplied = 0;
    std::array<std::size_t, cap> source_to_slot{};
    std::uint32_t defaults = 0;
};
constexpr bool valid_type(Type t) noexcept {
    return t == Type::i64 || t == Type::boolean || t == Type::string;
}
constexpr bool alpha(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
constexpr bool valid_name(std::string_view s) noexcept {
    if (s.empty() || s.size() > 128 || !alpha(s.front()) || s == "self" || s == "this") return false;
    for (char c : s) if (!alpha(c) && !(c >= '0' && c <= '9')) return false;
    return true;
}
// Shape-only bounded compiler staging. No expression evaluation, ownership
// authorization, receiver replacement, or modification of ordinary call slots.
// Inputs must subsequently be authenticated against checked declarations.
inline Plan build(const Slot* schema, std::size_t n, const Item* items,
                  std::size_t m, const std::string_view* ordinary,
                  std::size_t ordinary_n) noexcept {
    auto fail = [](Status s) { Plan p; p.status = s; return p; };
    if (n > cap || m > cap || ordinary_n > cap) return fail(Status::limit);
    if (n == 0 || !schema || (m && !items) || (ordinary_n && !ordinary)) return fail(Status::schema);
    for (std::size_t i = 0; i < n; ++i) {
        if (!valid_name(schema[i].name) || !valid_type(schema[i].type)) return fail(Status::schema);
        for (std::size_t j = 0; j < i; ++j) if (schema[i].name == schema[j].name) return fail(Status::schema);
        for (std::size_t j = 0; j < ordinary_n; ++j) if (schema[i].name == ordinary[j]) return fail(Status::schema);
    }
    Plan p;
    std::uint32_t seen = 0;
    for (std::size_t i = 0; i < m; ++i) {
        std::size_t j = 0;
        while (j < n && schema[j].name != items[i].name) ++j;
        if (j == n) return fail(Status::unknown);
        const auto bit = std::uint32_t{1} << j;
        if (seen & bit) return fail(Status::duplicate);
        if (!valid_type(items[i].type) || schema[j].type != items[i].type) return fail(Status::type);
        seen |= bit;
        p.source_to_slot[i] = j;
    }
    for (std::size_t j = 0; j < n; ++j) {
        const auto bit = std::uint32_t{1} << j;
        if (!(seen & bit)) {
            if (!schema[j].has_default) return fail(Status::missing);
            p.defaults |= bit;
        }
    }
    p.status = Status::ok;
    p.supplied = m;
    return p;
}
} // namespace atto::metadata_v1
