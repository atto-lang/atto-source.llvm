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
// Layout (seven little-endian u64 words, mirrored by
// runtime/AttoActorDeployV1.h `AttoActorCodeAbiV1`):
//   [0] magic "ATTOACT1"  [1] abi_version = 1  [2] field_count
//   [3] state_schema_id   [4] protocol_id      [5] flags
//   [6] supervisor_protocol_id (CONTROL contract between actor and parent)
#include "oreslang/frontend/Parser.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace atto::actor_image_v1 {

using oreslang::ActorDecl;
using oreslang::ScalarType;

inline constexpr std::uint64_t kMagic = 0x3154434F4F545441ull; // "ATTOACT1" (LE bytes)
inline constexpr std::uint64_t kAbiVersion = 1;
inline constexpr std::uint64_t kFlagTaskProfile = 1ull << 0;   // suspending Task<int> receiver
inline constexpr std::size_t kWords = 7;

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
    s += h.returns_void ? "void" : scalar_name(h.return_type);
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

inline std::uint64_t flags(const ActorDecl& actor) {
    return actor.on_message.actor_task_await_name.empty() ? 0 : kFlagTaskProfile;
}

} // namespace atto::actor_image_v1
