#pragma once
// Compile-time admission of an actor hot upgrade (atto-cbc21 HU02, HU03).
//
// `--actor-state-manifest=PATH` records what a hot deploy needs to know about
// every actor of an image: its state fields under their real names, its DATA
// protocol and its parent CONTROL contract. Compiling the next version with
// `--upgrade-from=PATH` applies the rules of `atto_actor_cohort_stage_v1`
// (runtime/AttoActorDeployV1.c) at compile time, and a program whose upgrade
// would be refused at staging produces no artifact:
//   - a field with the same name and type is carried;
//   - a new field takes its compile-time constant initializer;
//   - a removed, renamed or retyped field needs an `upgrade from` block that
//     names all previous fields, and is refused without one. A rename is never
//     inferred from spelling (atto-spec #684).
//
// The manifest is a compatibility record, NOT authority: anyone can write one,
// and nothing here proves that it describes the image that is really running.
// Staging therefore keeps its own check. The compile-time check compares real
// names, where the runtime compares FNV-1a-64 name ids, so on a hash collision
// it is the stricter of the two.
#include "oreslang/backend/AttoActorCodeImageV1.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace atto::actor_state_manifest_v1 {

namespace image = atto::actor_image_v1;
using oreslang::ActorDecl;
using oreslang::ScalarType;

inline constexpr std::string_view kHeader = "atto.actor.state-manifest.v1";
inline constexpr std::size_t kMaxBytes = 1u << 20;
inline constexpr std::size_t kMaxFields = 4096; // runtime descriptor limit

struct FieldState {
    std::string name;
    ScalarType type = ScalarType::I64;
    bool is_mutable = false;
    bool has_constant = false;
    std::int64_t constant = 0;
};

struct ActorState {
    std::string name;
    std::uint64_t flags = 0;
    std::uint64_t schema_id = 0;
    std::string protocol; // canonical DATA protocol
    std::string control;  // canonical parent CONTROL contract
    std::vector<FieldState> fields;
    /// Headers of this version's `upgrade from` blocks. Not in the manifest: a
    /// version is asked what it accepts only while it is being compiled.
    std::vector<std::vector<std::string>> upgrades_from;
};

using Manifest = std::vector<ActorState>;

[[noreturn]] inline void invalid(const std::string& why) {
    throw std::runtime_error("E_UPGRADE_MANIFEST_INVALID: " + why);
}

/// Identity of a parsed actor, computed by the same function the descriptor
/// uses, so a manifest edited by hand no longer matches its own schema id.
inline std::uint64_t schema_id(const ActorState& actor) {
    ActorDecl decl;
    decl.name = actor.name;
    for (const auto& f : actor.fields) {
        decl.fields.emplace_back();
        decl.fields.back().name = f.name;
        decl.fields.back().scalar_type = f.type;
        decl.fields.back().field_mutable = f.is_mutable;
    }
    return image::fnv1a64(image::state_schema_canonical(decl));
}

inline Manifest describe(const std::vector<ActorDecl>& actors) {
    Manifest out;
    for (const auto& actor : actors) {
        ActorState a;
        a.name = actor.name;
        a.flags = image::flags(actor);
        a.schema_id = image::fnv1a64(image::state_schema_canonical(actor));
        a.protocol = image::protocol_canonical(actor);
        a.control = image::supervisor_protocol_canonical(actor);
        for (const auto& field : actor.fields) {
            FieldState f;
            f.name = field.name;
            f.type = field.scalar_type;
            f.is_mutable = field.field_mutable;
            f.has_constant = image::upgrade_initializer(actor, field, f.constant);
            a.fields.push_back(std::move(f));
        }
        for (const auto& block : actor.migrations)
            if (!block.reverse) a.upgrades_from.push_back(block.header);
        out.push_back(std::move(a));
    }
    return out;
}

// One record per line, single spaces, LF endings, `end` last:
//   actor <Name> <flags> <schema id, 16 hex digits> <field count>
//   protocol <canonical string>
//   control <canonical string>
//   field <name> <int|bool|String> <mut|let> <const VALUE | computed>
inline std::string render(const Manifest& manifest) {
    std::string s(kHeader);
    s += "\n";
    for (const auto& a : manifest) {
        char id[17];
        std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(a.schema_id));
        s += "actor " + a.name + " " + std::to_string(a.flags) + " " + id + " " +
             std::to_string(a.fields.size()) + "\n";
        s += "protocol " + a.protocol + "\ncontrol " + a.control + "\n";
        for (const auto& f : a.fields)
            s += "field " + f.name + " " + image::scalar_name(f.type) + " " +
                 (f.is_mutable ? "mut" : "let") +
                 (f.has_constant ? " const " + std::to_string(f.constant) : " computed") + "\n";
    }
    return s + "end\n";
}

namespace detail {

class Lines {
public:
    explicit Lines(std::string_view text) : rest_(text) {}
    std::string_view next() {
        const auto eol = rest_.find('\n');
        if (eol == std::string_view::npos) invalid("truncated at line " + std::to_string(line_ + 1));
        const auto line = rest_.substr(0, eol);
        rest_.remove_prefix(eol + 1);
        ++line_;
        return line;
    }
    bool done() const { return rest_.empty(); }
    [[noreturn]] void bad(const std::string& why) const {
        invalid(why + " at line " + std::to_string(line_));
    }

private:
    std::string_view rest_;
    std::size_t line_ = 0;
};

inline std::vector<std::string_view> words(std::string_view line) {
    std::vector<std::string_view> out;
    for (;;) {
        const auto space = line.find(' ');
        out.push_back(line.substr(0, space));
        if (space == std::string_view::npos) return out;
        line.remove_prefix(space + 1);
    }
}

template <class T> T number(const Lines& in, std::string_view text, int base = 10) {
    T value{};
    const auto* end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value, base);
    if (text.empty() || parsed.ec != std::errc{} || parsed.ptr != end) in.bad("bad number");
    return value;
}

inline std::string payload(Lines& in, std::string_view key) {
    const auto line = in.next();
    if (line.size() <= key.size() || line.substr(0, key.size()) != key)
        in.bad("expected '" + std::string(key.substr(0, key.size() - 1)) + "'");
    return std::string(line.substr(key.size()));
}

} // namespace detail

inline Manifest parse(std::string_view text) {
    if (text.size() > kMaxBytes) invalid("larger than 1 MiB");
    detail::Lines in(text);
    if (in.next() != kHeader) in.bad("unknown format");
    Manifest out;
    for (;;) {
        const auto line = in.next();
        if (line == "end") break;
        const auto head = detail::words(line);
        if (head.size() != 5 || head[0] != "actor" || head[1].empty() || head[3].size() != 16)
            in.bad("expected 'actor' or 'end'");
        ActorState a;
        a.name = head[1];
        for (const auto& seen : out)
            if (seen.name == a.name) in.bad("duplicate actor");
        a.flags = detail::number<std::uint64_t>(in, head[2]);
        a.schema_id = detail::number<std::uint64_t>(in, head[3], 16);
        const auto count = detail::number<std::uint64_t>(in, head[4]);
        if (count == 0 || count > kMaxFields) in.bad("field count out of range");
        a.protocol = detail::payload(in, "protocol ");
        a.control = detail::payload(in, "control ");
        for (std::uint64_t i = 0; i < count; ++i) {
            const auto w = detail::words(in.next());
            const bool constant = w.size() == 6 && w[4] == "const";
            if (w[0] != "field" || !(constant || (w.size() == 5 && w[4] == "computed")) || w[1].empty())
                in.bad("bad field");
            FieldState f;
            f.name = w[1];
            for (const auto& seen : a.fields)
                if (seen.name == f.name) in.bad("duplicate field");
            if (w[2] == "int") f.type = ScalarType::I64;
            else if (w[2] == "bool") f.type = ScalarType::Bool;
            else if (w[2] == "String") f.type = ScalarType::String;
            else in.bad("unknown field type");
            if (w[3] != "mut" && w[3] != "let") in.bad("bad field mutability");
            f.is_mutable = w[3] == "mut";
            f.has_constant = constant;
            if (constant) f.constant = detail::number<std::int64_t>(in, w[5]);
            a.fields.push_back(std::move(f));
        }
        if (schema_id(a) != a.schema_id) in.bad("schema id does not match the fields");
        out.push_back(std::move(a));
    }
    if (!in.done()) invalid("data after 'end'");
    return out;
}

/// Every reason why `to` cannot replace `from` in place; empty means that the
/// migration is derivable. Mirrors `seam_compatible`, `code_only` and
/// `derive_plan` in runtime/AttoActorDeployV1.c.
inline std::vector<std::string> refusals(const ActorState& from, const ActorState& to) {
    std::vector<std::string> out;
    const auto refuse = [&](const char* code, const std::string& why) {
        out.push_back(std::string(code) + ": actor " + to.name + ": " + why);
    };
    if (from.protocol != to.protocol)
        refuse("E_UPGRADE_SEAM_INCOMPATIBLE", "message protocol changed from " + from.protocol +
               " to " + to.protocol);
    if (from.control != to.control)
        refuse("E_UPGRADE_SEAM_INCOMPATIBLE", "supervisor contract changed");
    if (from.flags != 0 || to.flags != 0)
        refuse("E_UPGRADE_SEAM_INCOMPATIBLE", "only synchronous receivers can be hot upgraded");

    const auto find = [](const ActorState& a, const std::string& name) {
        return std::find_if(a.fields.begin(), a.fields.end(),
                            [&](const FieldState& f) { return f.name == name; });
    };
    // A block that names exactly the previous fields answers for all of them;
    // the parser has already checked it. Header fields are int.
    const auto covers = [&](const std::vector<std::string>& header) {
        return header.size() == from.fields.size() &&
               std::all_of(header.begin(), header.end(), [&](const std::string& name) {
                   const auto old = find(from, name);
                   return old != from.fields.end() && old->type == ScalarType::I64;
               });
    };
    if (std::any_of(to.upgrades_from.begin(), to.upgrades_from.end(), covers)) return out;
    const std::string migrator = to.upgrades_from.empty() ? ", which needs an explicit migrator"
        : ", and no 'upgrade from' block names exactly the previous fields";
    for (const auto& old : from.fields) {
        const auto now = find(to, old.name);
        if (now == to.fields.end())
            refuse("E_UPGRADE_MIGRATE_MISSING", "field '" + old.name +
                   "' was removed or renamed" + migrator);
        else if (now->type != old.type)
            refuse("E_UPGRADE_MIGRATE_MISSING", "field '" + old.name + "' changed type from " +
                   image::scalar_name(old.type) + " to " + image::scalar_name(now->type) +
                   migrator);
    }
    for (const auto& now : to.fields)
        if (!now.has_constant && find(from, now.name) == from.fields.end())
            refuse("E_UPGRADE_FIELD_UNSOURCED", "new field '" + now.name +
                   "' has no literal initializer to start from");
    return out;
}

/// Throws, naming every offending field, unless each actor of the previous
/// version can be upgraded in place. Actors new in this version are fine.
inline void require_upgradable(const Manifest& from, const Manifest& to) {
    std::string all;
    const auto add = [&](const std::string& why) { all += (all.empty() ? "" : "; ") + why; };
    for (const auto& old : from) {
        const auto now = std::find_if(to.begin(), to.end(),
                                      [&](const ActorState& a) { return a.name == old.name; });
        if (now == to.end())
            add("E_UPGRADE_ACTOR_REMOVED: actor " + old.name + ": not defined by this version");
        else
            for (const auto& why : refusals(old, *now)) add(why);
    }
    if (!all.empty()) throw std::runtime_error(all);
}

} // namespace atto::actor_state_manifest_v1
