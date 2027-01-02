#pragma once
// Native actor code-image descriptor v1 (compiler side).
//
// Every native source actor type emits one immutable exported constant,
// `atto_actor_<Type>_abi_v1`, next to its `oreslang_actor_<Type>_init` and `_on_message`
// symbols. A hot-deploy loader compares the descriptor of an independently
// compiled image with the one of the running image before it may publish the
// new handler against the SAME runtime-owned actor heap.
//
// The digests are compatibility IDENTIFIERS, not authority: FNV-1a-64 is not
// collision resistant and the canonical strings are public. Authenticity of an
// image comes from the trusted loader/admission path, never from this struct.
//
// Layout (eight little-endian u64 words, mirrored by
// runtime/AttoActorDeployV1.h `AttoActorCodeAbiV1`):
//   [0] magic "ATTOACT1"  [1] abi_version = 1  [2] field_count
//   [3] state_schema_id   [4] protocol_id      [5] flags
//   [6] supervisor_protocol_id (CONTROL contract between actor and parent)
//   [7] slot_capacity (at least one physical slot)
#include "oreslang/frontend/Parser.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace atto::actor_image_v1 {

using oreslang::ActorDecl;
using oreslang::ScalarType;

inline constexpr std::uint64_t kMagic = 0x3154434F4F545441ull; // "ATTOACT1" (LE bytes)
inline constexpr std::uint64_t kAbiVersion = 1;
inline constexpr std::uint64_t kFlagTaskProfile = 1ull << 0;   // suspending Task<int> receiver
// Hosted isolated HTTP images cannot be installed by the scalar shared-domain deploy ABI.
inline constexpr std::uint64_t kFlagIsolatedHosted = 1ull << 1;
inline constexpr std::size_t kWords = 8;

// A heap requires positive capacity even when its source schema is empty.
// Leave the spare slot uninitialized and inaccessible as an actor field.
inline std::size_t slot_capacity(const ActorDecl& actor) {
    const auto slots = actor.fields.size() + actor.on_message.locals.size();
    return slots == 0 ? 1 : slots;
}

inline std::uint64_t fnv1a64(std::string_view bytes) {
    std::uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c : bytes) {
        h ^= c;
        h *= 0x100000001b3ull;
    }
    return h;
}

inline const char* scalar_name(ScalarType t) {
    switch (t) {
        case ScalarType::I64: return "int";
        case ScalarType::Bool: return "bool";
        case ScalarType::String: return "String";
    }
    return "?";
}

/// Canonical state schema: actor type, then every actor-owned slot in heap
/// index order with its scalar type and mutability. Reordering, renaming,
/// retyping, adding or removing a field changes the identity.
inline std::string state_schema_canonical(const ActorDecl& actor) {
    std::string s = "atto.actor.state.v1|" + actor.name + "|";
    for (std::size_t i = 0; i < actor.fields.size(); ++i) {
        const auto& f = actor.fields[i];
        s += std::to_string(i) + ":" + f.name + ":" + scalar_name(f.scalar_type) + ":" +
             (f.field_mutable ? "mut" : "let") + "|";
    }
    return s;
}

/// Canonical DATA protocol: the receiver's parameter and result shape.
inline std::string protocol_canonical(const ActorDecl& actor) {
    const auto& h = actor.on_message;
    std::string s = "atto.actor.protocol.v1|" + actor.name + "|on_message(";
    for (std::size_t i = 0; i < h.parameters.size(); ++i) {
        if (i) s += ",";
        s += scalar_name(h.parameters[i].scalar_type);
    }
    s += ")->";
    s += h.returns_void || actor.canonical_receive() ? "void" : scalar_name(h.return_type);
    if (!h.actor_task_await_name.empty()) s += "|task";
    return s;
}

/// Canonical CONTROL contract between the actor and its parent supervisor:
/// which lifecycle notices the child emits and which CONTROL it accepts.
/// Native source actors are all children of the runtime root supervisor and
/// speak the same v1 contract today; a guest-defined supervisor or a changed
/// stop/restart contract must change this string so a deploy that would break
/// the supervisor/actor seam is refused at staging instead of at runtime.
inline std::string supervisor_protocol_canonical(const ActorDecl& actor) {
    return std::string("atto.actor.control.v1|parent=runtime-root|") +
           "child=" + actor.name +
           "|emits=ready,stopped,panic|accepts=init,stop|restart=new-incarnation";
}

// Per-field table `atto_actor_<Type>_fields_v1` (i64 words):
//   [0] field count N, then N entries of kFieldWords words, heap index order:
//   name_id (fnv1a64 of the field name), type tag (0 int, 1 bool, 2 String),
//   mutable (0/1), has_constant_initializer (0/1; 0 for a field on_start assigns), constant
//   initializer value.
// A deploy layer derives a code+schema migration from two tables only for
// same-name same-type copies and newly added fields with constant
// initializers; anything else (removed, renamed, retyped fields, or a new
// field whose initializer is not a compile-time constant) needs an explicit
// migrator and is refused in v1.
inline constexpr std::size_t kFieldWords = 5;

inline std::uint64_t type_tag(ScalarType t) {
    switch (t) {
        case ScalarType::I64: return 0;
        case ScalarType::Bool: return 1;
        case ScalarType::String: return 2;
    }
    return 3;
}

/// Integer / bool literals and a negated integer literal are constants.
inline bool constant_initializer(const oreslang::Expression* e, std::int64_t& out) {
    using K = oreslang::Expression::Kind;
    if (!e) return false;
    if (e->kind == K::Integer) { out = e->integer; return true; }
    if (e->kind == K::Boolean) { out = e->boolean ? 1 : 0; return true; }
    if (e->kind == K::Negate && e->left && e->left->kind == K::Integer &&
        e->left->integer != INT64_MIN) {
        out = -e->left->integer;
        return true;
    }
    return false;
}

/// The value a hot upgrade may give this field when it is new in the upgraded
/// actor. A field on_start assigns has none: the incarnation is kept, so
/// on_start will not run and the declared initializer is not its start value.
inline bool upgrade_initializer(const ActorDecl& actor, const oreslang::LocalBinding& field,
                                std::int64_t& out) {
    if (actor.on_start)
        for (const auto& step : actor.on_start->actor_field_writes)
            if (!step.binds_local && step.field == field.name) return false;
    return constant_initializer(field.initializer.get(), out);
}

inline std::vector<std::uint64_t> field_table(const ActorDecl& actor) {
    std::vector<std::uint64_t> words{actor.fields.size()};
    for (const auto& f : actor.fields) {
        std::int64_t init = 0;
        const bool constant = upgrade_initializer(actor, f, init);
        words.push_back(fnv1a64(f.name));
        words.push_back(type_tag(f.scalar_type));
        words.push_back(f.field_mutable ? 1 : 0);
        words.push_back(constant ? 1 : 0);
        words.push_back(static_cast<std::uint64_t>(constant ? init : 0));
    }
    return words;
}

inline std::uint64_t flags(const ActorDecl& actor) {
    return (actor.on_message.actor_task_await_name.empty() ? 0 : kFlagTaskProfile) |
        (actor.execution_domain == oreslang::ActorExecutionDomain::Isolated ? kFlagIsolatedHosted : 0);
}

// `atto_actor_<Type>_traits_v1` (u64 words), only for an int-only actor with
// `receive(ActorMail<int>)`: [0] size of the table in bytes, [1] 1 if the
// source has `self.send`, else 0. Without it a returned 0 is ambiguous. A host
// may ignore the table. Later traits go at the end.
inline bool has_traits(const ActorDecl& actor) {
    if (!actor.sealed_receive || actor.ingress != oreslang::ActorIngress::LegacyI64 || flags(actor) != 0)
        return false;
    for (const auto& field : actor.fields)
        if (field.scalar_type != ScalarType::I64) return false;
    return true;
}
inline std::vector<std::uint64_t> traits_table(const ActorDecl& actor) {
    return {2 * sizeof(std::uint64_t), actor.replies ? 1ull : 0ull};
}

} // namespace atto::actor_image_v1
