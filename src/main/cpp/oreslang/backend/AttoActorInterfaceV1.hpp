#pragma once
// Generated interface files for one native int actor.
//
//   --actor-abi=PATH        `.attoabi`: the compiled image. Its symbols,
//       compatibility ids, state slots in heap order and migration headers in
//       the order the code reads them.
//   --actor-interface=PATH  `.attoi`: the actor. What it receives and replies,
//       its state by name, and the versions it upgrades from or downgrades to.
//
// atto-source.cranelift writes the same bytes from its own parser
// (src/actor_scalar_profile_v1/interface.rs). Both files are descriptions, NOT
// authority: nothing in them proves which image is running.
#include "oreslang/backend/AttoActorCodeImageV1.hpp"
#include "oreslang/frontend/NativeOresiV1Admission.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace atto::actor_interface_v1 {

namespace image = atto::actor_image_v1;
using oreslang::ActorDecl;
using oreslang::ScalarType;

inline constexpr char kAbiProfile[] = "atto-actor-image-int-v1";
inline constexpr char kInterfaceFormat[] = "atto-actor-interface-int-v1";

/// The one actor these files can describe. Anything else is refused by name:
/// a file that left something out would read as if the actor did not have it.
inline const ActorDecl& require_describable(const std::vector<ActorDecl>& actors) {
    const auto refuse = [](const std::string& why) {
        throw std::runtime_error("E_ACTOR_INTERFACE_UNSUPPORTED: " + why);
    };
    if (actors.size() != 1) refuse("the program must define exactly one actor");
    const auto& actor = actors.front();
    if (!actor.sealed_receive || actor.ingress != oreslang::ActorIngress::LegacyI64)
        refuse("actor " + actor.name + " must use receive(ActorMail<int>)");
    if (image::flags(actor) != 0)
        refuse("actor " + actor.name + " suspends or runs isolated");
    for (const auto& field : actor.fields)
        if (field.scalar_type != ScalarType::I64)
            refuse("actor " + actor.name + ": field '" + field.name + "' is not int");
    return actor;
}

namespace detail {

// Every name is an ASCII identifier, so no value needs JSON escaping.
inline std::string joined(const std::vector<std::string>& items, const char* open,
                          const char* separator, const char* close) {
    if (items.empty()) return "[]";
    std::string s = open;
    for (std::size_t i = 0; i < items.size(); ++i) s += (i ? separator : "") + items[i];
    return s + close;
}
inline std::string rows(const std::vector<std::string>& items) {
    return joined(items, "[\n", ",\n", "\n]");
}
inline std::string names(std::vector<std::string> list) {
    for (auto& name : list) name = "\"" + name + "\"";
    return joined(list, "[", ",", "]");
}
inline std::string boolean(bool value) { return value ? "true" : "false"; }
inline std::string id(std::string_view canonical) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx",
                  static_cast<unsigned long long>(image::fnv1a64(canonical)));
    return hex;
}

/// The constant a derived upgrade may give this field when it is new.
inline std::string upgrade_value(const ActorDecl& actor, const oreslang::LocalBinding& field) {
    std::int64_t value = 0;
    return image::upgrade_initializer(actor, field, value) ? std::to_string(value) : "null";
}

/// The headers of one direction. A block matches by name, so order is dropped.
inline std::string versions(const ActorDecl& actor, bool reverse) {
    std::vector<std::vector<std::string>> headers;
    for (const auto& block : actor.migrations) {
        if (block.reverse != reverse) continue;
        headers.push_back(block.header);
        std::sort(headers.back().begin(), headers.back().end());
    }
    std::sort(headers.begin(), headers.end());
    std::vector<std::string> items;
    for (const auto& header : headers) items.push_back(names(header));
    return joined(items, "[", ",", "]");
}

/// Each part has its own domain, so one can change without the other.
inline std::string digest(const std::string& part, const std::string& text) {
    std::string bytes = std::string(kInterfaceFormat) + ":" + part;
    bytes.push_back('\0');
    bytes += text;
    return oreslang::package_interface::sha256({bytes.begin(), bytes.end()});
}

} // namespace detail

inline std::string render_abi(const ActorDecl& actor) {
    using namespace detail;
    const std::string& name = actor.name;
    std::vector<std::string> fields, blocks;
    for (const auto& f : actor.fields)
        fields.push_back("{\"name\":\"" + f.name + "\",\"name_id\":\"" + id(f.name) +
                         "\",\"type\":\"int64\",\"mutable\":" + boolean(f.field_mutable) +
                         ",\"upgrade_value\":" + upgrade_value(actor, f) + "}");
    for (const auto& block : actor.migrations)
        blocks.push_back(std::string("{\"direction\":\"") +
                         (block.reverse ? "downgrade" : "upgrade") +
                         "\",\"fields\":" + names(block.header) + "}");
    return std::string("{\"profile\":\"") + kAbiProfile + "\",\"actor\":\"" + name +
           "\",\"abi\":\"cdecl\",\"flags\":0,\n\"state_schema_id\":\"" +
           id(image::state_schema_canonical(actor)) + "\",\"protocol_id\":\"" +
           id(image::protocol_canonical(actor)) + "\",\"control_id\":\"" +
           id(image::supervisor_protocol_canonical(actor)) +
           "\",\n\"symbols\":{\"descriptor\":\"atto_actor_" + name +
           "_abi_v1\",\"fields\":\"atto_actor_" + name + "_fields_v1\",\"migrations\":" +
           (blocks.empty() ? "null" : "\"atto_actor_" + name + "_migrations_v1\"") +
           ",\"init\":\"oreslang_actor_" + name + "_init\",\"on_message\":\"oreslang_actor_" +
           name + "_on_message\"},\n" +
           "\"message_type\":\"int64\",\"result_type\":\"int64\",\"replies\":" +
           boolean(actor.replies) + ",\n\"fields\":" + rows(fields) + ",\n\"migrations\":" +
           rows(blocks) + "}\n";
}

/// `serial` is left out: it changes what the source may write, and no sender
/// or upgrade can tell the difference.
inline std::string render_interface(const ActorDecl& actor) {
    using namespace detail;
    const std::string messages =
        std::string("{\"format\":\"") + kInterfaceFormat + "\",\"actor\":\"" + actor.name +
        "\",\"receives\":[\"int\"],\"replies\":" +
        (actor.replies ? "[\"int\"]" : "[]") + ",\"may_panic\":true,\n";
    std::vector<std::pair<std::string, std::string>> fields;
    for (const auto& f : actor.fields)
        fields.emplace_back(f.name, "{\"name\":\"" + f.name + "\",\"type\":\"int\",\"mutable\":" +
                                        boolean(f.field_mutable) + ",\"upgrade_value\":" +
                                        upgrade_value(actor, f) + "}");
    std::sort(fields.begin(), fields.end());
    std::vector<std::string> sorted;
    for (auto& field : fields) sorted.push_back(std::move(field.second));
    const std::string state = "\"state\":" + rows(sorted) + ",\n\"upgrades_from\":" +
                              versions(actor, false) + ",\"downgrades_to\":" +
                              versions(actor, true) + ",\n";
    return messages + state +
           "\"not_covered\":[\"package_identity\",\"message_names\",\"supervision\"],\n"
           "\"messages_sha256\":\"" + digest("messages", messages) +
           "\",\n\"state_sha256\":\"" + digest("state", state) + "\"}\n";
}

} // namespace atto::actor_interface_v1
