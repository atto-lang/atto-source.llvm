#pragma once
// Narrow static header witness on three captured source strings. No production
// typed AST, package authentication, body validation, LLVM IR or authority.
#include "oreslang/frontend/ActorDeclaredHeaderAdmission.hpp"
#include <set>

namespace oreslang::frontend {
enum class HeaderScalar { Int, Bool, Void };
struct HeaderScalarParam {
    HeaderScalar type;
    bool mutable_binding;
    bool operator==(const HeaderScalarParam& rhs) const {
        return type == rhs.type && mutable_binding == rhs.mutable_binding;
    }
};
struct HeaderScalarSignature {
    std::string name;
    std::vector<HeaderScalarParam> parameters;
    HeaderScalar result;
    bool operator==(const HeaderScalarSignature& rhs) const {
        return name == rhs.name && result == rhs.result && parameters == rhs.parameters;
    }
};
enum class ScalarHeaderAdmission { MetadataOnly, SignatureMismatch };
inline void scalar_header_reject(const char* why) {
    throw std::runtime_error(std::string("ACTOR_SCALAR_HEADER_REJECT: ") + why);
}
inline ActorHeaderTokens scalar_header_tokens(std::string_view source) {
    if (source.empty() || source.size() > 65536 ||
        source.find('\0') != std::string_view::npos)
        scalar_header_reject("source byte budget or NUL");
    return ActorHeaderTokens(source);
}
inline std::string scalar_header_name(ActorHeaderTokens& t) {
    auto name = t.identifier();
    // This is a restricted header grammar, not the general language lexer.
    static const std::set<std::string> denied{
        "_","declare","define","actor","contract","namespace","use","pub","private",
        "implements","for","as","mtd","end","int","bool","boolean","void","mut",
        "return","true","false","external","async","routine","take","borrow",
        "init","receive","send","endWithCleanup","tear_down","handle_state",
        "on_panic","on_throw","on_throws","on_raise","on_recover","on_start",
        "on_stop","on_restart"};
    if (denied.count(name)) scalar_header_reject("reserved identifier");
    return name;
}
inline std::string scalar_header_namespace(ActorHeaderTokens& t) {
    t.consume("use");
    t.expect("namespace");
    auto ns = scalar_header_name(t);
    t.expect(";");
    return ns;
}
inline HeaderScalar scalar_header_type(ActorHeaderTokens& t, bool allow_void) {
    if (t.consume("int")) return HeaderScalar::Int;
    if (t.consume("bool") || t.consume("boolean")) return HeaderScalar::Bool;
    if (allow_void && t.consume("void")) return HeaderScalar::Void;
    scalar_header_reject("unsupported scalar type");
    throw std::logic_error("unreachable");
}
inline HeaderScalarSignature scalar_header_signature(ActorHeaderTokens& t) {
    HeaderScalarSignature sig{scalar_header_name(t), {}, HeaderScalar::Void};
    std::set<std::string> names;
    t.expect("(");
    if (!t.consume(")")) {
        do {
            if (sig.parameters.size() >= 64) scalar_header_reject("arity budget");
            const auto type = scalar_header_type(t, false);
            const bool mut = t.consume("mut");
            if (!names.insert(scalar_header_name(t)).second)
                scalar_header_reject("duplicate parameter binding");
            sig.parameters.push_back({type, mut});
        } while (t.consume(","));
        t.expect(")");
    }
    t.expect(":");
    sig.result = scalar_header_type(t, true);
    return sig;
}
inline ScalarHeaderAdmission verify_scalar_actor_headers_only(
        std::string_view actor_source, std::string_view contract_source,
        std::string_view method_source) {
    auto actor = scalar_header_tokens(actor_source);
    const auto ns = scalar_header_namespace(actor);
    actor.expect_all({"declare","pub","actor"});
    const auto actor_name = scalar_header_name(actor);
    actor.expect("implements");
    const auto contract_name = scalar_header_name(actor);
    actor.expect(";"); actor.finish();

    auto contract = scalar_header_tokens(contract_source);
    if (scalar_header_namespace(contract) != ns)
        scalar_header_reject("foreign contract namespace");
    contract.expect_all({"define","pub","contract"});
    contract.expect(contract_name);
    contract.expect_all({"for","actor","as","mtd"});
    const auto required = scalar_header_signature(contract);
    contract.expect_all({";","end"}); contract.finish();

    auto method = scalar_header_tokens(method_source);
    if (scalar_header_namespace(method) != ns)
        scalar_header_reject("foreign method namespace");
    method.expect_all({"pub","mtd","("});
    method.expect(actor_name);
    (void)scalar_header_name(method);
    method.expect(")");
    const auto offered = scalar_header_signature(method);
    method.body_only(); // Opaque balanced body; no typing or execution.
    return required == offered ? ScalarHeaderAdmission::MetadataOnly
                               : ScalarHeaderAdmission::SignatureMismatch;
}
} // namespace oreslang::frontend
