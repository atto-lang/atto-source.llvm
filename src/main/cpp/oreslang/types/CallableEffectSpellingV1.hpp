#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string_view>

namespace oreslang::effect_spelling_v1 {
// Header vocabulary only: never reinterpret this mask as FunctionEffects.
enum class Form { Prefix, Trailing, Annotation };
struct Spelling { Form form; std::string_view token; };
using Row = std::uint16_t;
inline constexpr std::array<std::string_view,12> trailing{
    "throws", "raises", "panics", "suspends", "blocking", "allocates",
    "locks", "spawns", "sends", "receives", "nondeterministic", "unsafe"};
inline constexpr std::array<std::string_view,12> annotation{
    "Throws", "Raises", "Panics", "Suspends", "Blocking", "Allocates",
    "Locks", "Spawns", "Sends", "Receives", "Nondeterministic", "Unsafe"};
inline Row decode(Spelling e) {
    constexpr Row suspension = 1u << 3;
    if (e.form == Form::Prefix) {
        if (e.token == "susp" || e.token == "suspends" || e.token == "async" || e.token == "⧖" || e.token == "∂")
            return suspension;
    } else if (e.form == Form::Trailing || e.form == Form::Annotation) {
        if (e.form == Form::Trailing && e.token == "susp") return suspension;
        const auto& names = e.form == Form::Trailing ? trailing : annotation;
        for (std::size_t i=0; i<names.size(); ++i)
            if (e.token == names[i]) return static_cast<Row>(1u << i);
    }
    throw std::invalid_argument("E_EFFECT_HEADER: unknown or misplaced effect");
}
inline Row normalize(std::span<const Spelling> entries) {
    if (entries.size() > trailing.size())
        throw std::invalid_argument("E_EFFECT_HEADER: too many entries");
    Row row = 0;
    for (const auto e : entries) {
        const Row bit = decode(e);
        if (row & bit) throw std::invalid_argument("E_EFFECT_HEADER: duplicate effect");
        row = static_cast<Row>(row | bit);
    }
    return row;
}
} // namespace oreslang::effect_spelling_v1
