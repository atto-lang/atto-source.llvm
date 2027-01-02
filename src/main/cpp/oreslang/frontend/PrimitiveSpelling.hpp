#pragma once

#include <string_view>

namespace oreslang::frontend {

// Import-free primitive type names (atto-spec `automatic-prelude-v1`).
// Tokenizers resolve an alias once, so every later type check, reserved-name
// check and lowering sees one spelling. An alias never changes the width.
// Keep this table in step with frontend/src/primitive_spelling.rs.

// The one spelling the compiler uses for a primitive type name.
// Any other word is returned unchanged.
constexpr std::string_view canonical_primitive(std::string_view word) noexcept {
    struct Alias { std::string_view spelling, canonical; };
    constexpr Alias aliases[] = {
        {"i64", "int"},    {"int64", "int"},
        {"int8", "i8"},    {"int16", "i16"},   {"int32", "i32"},
        {"uint8", "u8"},   {"uint16", "u16"},  {"uint32", "u32"},
        {"uint", "u64"},   {"uint64", "u64"},
        {"boolean", "bool"},
    };
    for (const auto& alias : aliases)
        if (word == alias.spelling) return alias.canonical;
    return word;
}

// canonical_primitive, except for a member name: `value.int64` names a member.
constexpr std::string_view canonical_primitive_after(std::string_view previous,
                                                     std::string_view word) noexcept {
    return previous == "." ? word : canonical_primitive(word);
}

// A primitive other than int and bool, in its canonical spelling.
constexpr bool narrow_primitive(std::string_view word) noexcept {
    return word == "i8" || word == "i16" || word == "i32" || word == "u8" ||
           word == "u16" || word == "u32" || word == "u64";
}

static_assert(canonical_primitive("int64") == "int" && canonical_primitive("i64") == "int");
static_assert(canonical_primitive("int32") == "i32" && canonical_primitive("uint") == "u64");
static_assert(canonical_primitive("boolean") == "bool" && canonical_primitive("Int64") == "Int64");
static_assert(canonical_primitive_after(".", "int64") == "int64");

} // namespace oreslang::frontend
