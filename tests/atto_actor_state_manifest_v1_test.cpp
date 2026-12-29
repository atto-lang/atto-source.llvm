// Differential test: the compile-time verdict of AttoActorStateManifestV1.hpp
// against the real `atto_actor_cohort_stage_v1`, over every ordered pair of
// 0..2-field schemas drawn from two names, three types, both mutabilities and
// constant/computed initializers. Native .atto actors only have int fields
// today, so this is also the only coverage of the retype refusal.
// Second half: a manifest that is not exactly well formed is rejected.
#include "oreslang/backend/AttoActorStateManifestV1.hpp"
#include "oreslang/runtime/AttoActorDeployV1.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace m = atto::actor_state_manifest_v1;
namespace img = atto::actor_image_v1;
using oreslang::ScalarType;

#define CHECK(x) do { if (!(x)) { \
    std::fprintf(stderr, "ATTO_STATE_MANIFEST_FAIL line %d: %s\n", __LINE__, #x); std::abort(); } } while (0)

namespace {

void unused_init(OresActorI64Heap*, uint64_t, uint64_t) {}
int64_t unused_message(OresActorI64Heap*, uint64_t, uint64_t, int64_t) { return 0; }

m::ActorState actor(std::vector<m::FieldState> fields) {
    m::ActorState a;
    a.name = "Counter";
    a.protocol = "atto.actor.protocol.v1|Counter|on_message(int)->int";
    a.control = "control";
    a.fields = std::move(fields);
    a.schema_id = m::schema_id(a);
    return a;
}

AttoActorImageV1* runtime_image(const m::ActorState& a) {
    const AttoActorCodeAbiV1 abi = {
        ATTO_ACTOR_CODE_ABI_MAGIC, ATTO_ACTOR_CODE_ABI_VERSION, a.fields.size(), a.schema_id,
        img::fnv1a64(a.protocol), a.flags, img::fnv1a64(a.control), a.fields.size()};
    std::vector<uint64_t> table{a.fields.size()};
    for (const auto& f : a.fields)
        for (uint64_t word : {img::fnv1a64(f.name), img::type_tag(f.type),
                              uint64_t{f.is_mutable}, uint64_t{f.has_constant},
                              static_cast<uint64_t>(f.constant)})
            table.push_back(word);
    AttoActorImageV1* image = nullptr;
    CHECK(atto_actor_image_static_v1(a.name.c_str(), &abi, table.data(), unused_init,
                                     unused_message, &image) == ATTO_DEPLOY_OK);
    return image;
}

bool runtime_accepts(const m::ActorState& from, const m::ActorState& to) {
    AttoActorImageV1* stable = runtime_image(from);
    AttoActorImageV1* candidate = runtime_image(to);
    AttoActorCohortV1* cohort = nullptr;
    CHECK(atto_actor_cohort_open_v1(stable, 1, 1, &cohort) == ATTO_DEPLOY_OK);
    const auto status = atto_actor_cohort_stage_v1(cohort, candidate);
    CHECK(status == ATTO_DEPLOY_OK || status == ATTO_DEPLOY_INCOMPATIBLE);
    atto_actor_cohort_close_v1(cohort);
    CHECK(atto_actor_image_retire_v1(candidate) == ATTO_DEPLOY_OK);
    CHECK(atto_actor_image_retire_v1(stable) == ATTO_DEPLOY_OK);
    return status == ATTO_DEPLOY_OK;
}

std::string refusal(const m::Manifest& from, const m::Manifest& to) {
    try {
        m::require_upgradable(from, to);
    } catch (const std::exception& e) {
        return e.what();
    }
    return "";
}

bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

void differential() {
    std::vector<std::vector<m::FieldState>> choices(2);
    for (int name = 0; name < 2; ++name)
        for (auto type : {ScalarType::I64, ScalarType::Bool, ScalarType::String})
            for (bool is_mutable : {false, true})
                for (bool constant : {false, true})
                    choices[name].push_back({name ? "b" : "a", type, is_mutable, constant, constant ? 1 : 0});
    std::vector<m::ActorState> schemas;
    for (const auto& a : choices[0]) schemas.push_back(actor({a}));
    for (const auto& b : choices[1]) schemas.push_back(actor({b}));
    for (const auto& a : choices[0])
        for (const auto& b : choices[1]) {
            schemas.push_back(actor({a, b}));
            schemas.push_back(actor({b, a}));
        }
    std::size_t accepted = 0, refused = 0;
    for (const auto& from : schemas)
        for (const auto& to : schemas) {
            const bool compile_time = refusal({from}, {to}).empty();
            CHECK(compile_time == runtime_accepts(from, to));
            ++(compile_time ? accepted : refused);
        }
    CHECK(accepted > 0 && refused > 0);

    // The parts of the seam that are not state.
    const auto base = actor({{"a", ScalarType::I64, true, true, 0}});
    auto protocol = base, control = base, task = base;
    protocol.protocol += "x";
    control.control += "x";
    task.flags = img::kFlagTaskProfile;
    for (const auto& to : {protocol, control, task}) {
        CHECK(!runtime_accepts(base, to));
        CHECK(has(refusal({base}, {to}), "E_UPGRADE_SEAM_INCOMPATIBLE"));
    }
    std::printf("ATTO_STATE_MANIFEST_DIFFERENTIAL_PASS pairs=%zu accepted=%zu refused=%zu\n",
                accepted + refused, accepted, refused);
}

void diagnostics() {
    const auto from = actor({{"total", ScalarType::I64, true, true, 0}, {"on", ScalarType::I64, true, true, 0}});
    const auto to = actor({{"sum", ScalarType::I64, true, false, 0}, {"on", ScalarType::Bool, true, true, 0}});
    const auto why = refusal({from}, {to});
    CHECK(has(why, "E_UPGRADE_MIGRATE_MISSING: actor Counter: field 'total' was removed or renamed"));
    CHECK(has(why, "E_UPGRADE_MIGRATE_MISSING: actor Counter: field 'on' changed type from int to bool"));
    CHECK(has(why, "E_UPGRADE_FIELD_UNSOURCED: actor Counter: new field 'sum'"));
    auto other = from;
    other.name = "Other";
    CHECK(has(refusal({from}, {other}), "E_UPGRADE_ACTOR_REMOVED: actor Counter"));
    CHECK(refusal({from}, {from, other}).empty());
    std::printf("ATTO_STATE_MANIFEST_DIAGNOSTICS_PASS\n");
}

bool rejected(const std::string& text) {
    try {
        (void)m::parse(text);
    } catch (const std::exception& e) {
        return has(e.what(), "E_UPGRADE_MANIFEST_INVALID");
    }
    return false;
}

void format() {
    const m::Manifest manifest{actor({{"total", ScalarType::I64, true, true, INT64_MIN},
                                      {"label", ScalarType::String, false, false, 0}})};
    const auto text = m::render(manifest);
    CHECK(m::render(m::parse(text)) == text);
    // Every strict prefix is refused, so a torn write is never a manifest.
    for (std::size_t n = 0; n < text.size(); ++n) CHECK(rejected(text.substr(0, n)));
    const auto with = [&](const char* old, const char* now) {
        const auto at = text.find(old);
        CHECK(at != std::string::npos);
        return text.substr(0, at) + now + text.substr(at + std::string(old).size());
    };
    CHECK(rejected(text + "x"));
    CHECK(rejected(with("manifest.v1", "manifest.v2")));
    CHECK(rejected(with("field total", "field sum"))); // edited: schema id differs
    CHECK(rejected(with(" int mut", " bool mut")));
    CHECK(rejected(with(" int mut", " int let")));
    CHECK(rejected(with(" int mut", " long mut")));
    CHECK(rejected(with("field label", "field total")));
    CHECK(rejected(with("const -9223372036854775808", "const -9223372036854775809")));
    CHECK(rejected(with("const -", "const ")));
    CHECK(rejected(with("computed", "computed ")));
    CHECK(rejected(with(" 2\nprotocol", " 1\nprotocol")));
    CHECK(rejected(with(" 2\nprotocol", " 99999999999999999999\nprotocol")));
    const auto body = text.substr(text.find("actor "), text.size() - text.find("actor ") - 4);
    CHECK(rejected(with("end\n", (body + "end\n").c_str()))); // duplicate actor
    CHECK(rejected(std::string(m::kMaxBytes + 1, 'x')));
    std::printf("ATTO_STATE_MANIFEST_FORMAT_PASS prefixes=%zu\n", text.size());
}

} // namespace

int main() {
    differential();
    diagnostics();
    format();
    std::printf("ATTO_ACTOR_STATE_MANIFEST_V1_PASS\n");
}
