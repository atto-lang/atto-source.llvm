#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

// Portable compiler-side reference only. No AST, manifest or runtime authority.
enum class Scalar { integer, boolean };
enum class Binding { let, val };
struct Identity {
    std::string_view package, ns, actor;
    bool operator==(const Identity&) const = default;
};
struct Field {
    std::string_view name;
    Scalar type;
    Binding binding;
    bool initialized;
    bool operator==(const Field&) const = default;
};
struct Requirement {
    std::string_view name;
    Scalar type;
    Binding binding;
    bool borrowed, generic, mutable_referent;
};
// Match Java Character.isWhitespace for canonical UTF-8 metadata strings.
// This is a reference blank-name guard, not a Unicode identifier grammar or
// a UTF-8 validator. Authenticated schema/source validation stays separate.
static bool metadata_blank(std::string_view name) {
    constexpr std::array<std::string_view, 15> unicode_spaces{
        "\xE1\x9A\x80", // U+1680
        "\xE2\x80\x80", "\xE2\x80\x81", "\xE2\x80\x82", "\xE2\x80\x83",
        "\xE2\x80\x84", "\xE2\x80\x85", "\xE2\x80\x86",
        "\xE2\x80\x88", "\xE2\x80\x89", "\xE2\x80\x8A",
        "\xE2\x80\xA8", "\xE2\x80\xA9", "\xE2\x81\x9F", "\xE3\x80\x80"
    };
    while (!name.empty()) {
        const auto c = static_cast<unsigned char>(name.front());
        if ((c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x20)) {
            name.remove_prefix(1);
            continue;
        }
        const auto match = std::find_if(unicode_spaces.begin(), unicode_spaces.end(),
            [&](std::string_view space) { return name.starts_with(space); });
        if (match == unicode_spaces.end()) return false;
        name.remove_prefix(match->size());
    }
    return true;
}
static bool admissible(Identity required, Identity actual, unsigned flags,
                       const Requirement& req, const std::vector<Field>& fields) {
    if (required != actual || metadata_blank(required.package) || metadata_blank(required.ns) || metadata_blank(required.actor)
        || metadata_blank(req.name) || flags != 3U || req.borrowed || req.generic
        || (req.binding == Binding::let && req.mutable_referent)
        || (req.type != Scalar::integer && req.type != Scalar::boolean)
        || (req.binding != Binding::let && req.binding != Binding::val)) return false;
    unsigned count = 0;
    bool valid = false;
    for (const auto& field : fields) {
        if (metadata_blank(field.name)) return false;
        if (field.name != req.name) continue;
        count = std::min(2U, count + 1U);
        valid |= field.initialized && field.type == req.type && field.binding == req.binding;
    }
    return count == 1U && valid;
}
static constexpr Identity owner{"pkg", "billing", "Worker"};
static bool oracle(Identity actual, unsigned flags, const Requirement& req,
                   const std::vector<Field>& fields) {
    const auto named = std::count_if(fields.begin(), fields.end(), [&](const Field& f) {return f.name == req.name;});
    const auto valid = std::count(fields.begin(), fields.end(), Field{req.name,req.type,req.binding,true});
    return actual == owner && flags == 3U && !req.borrowed && !req.generic
        && (req.binding == Binding::val || !req.mutable_referent) && named == 1 && valid == 1;
}
static std::uint64_t checked = 0, accepted = 0;
static void require(bool b) { if (!b) throw std::runtime_error("sealed-field oracle mismatch"); }
static void compare(Identity actual, unsigned flags, const Requirement& req, const std::vector<Field>& fields) {
    const bool observed = admissible(owner, actual, flags, req, fields);
    require(observed == oracle(actual, flags, req, fields));
    ++checked;
    if (observed) ++accepted;
}
static void enumerate(const Requirement& req, std::vector<Field>& fields, const std::vector<Field>& alphabet, unsigned left) {
    compare(owner, 3U, req, fields);
    if (left == 0) return;
    for (const auto& f : alphabet) {
        fields.push_back(f);
        enumerate(req, fields, alphabet, left - 1);
        fields.pop_back();
    }
}
int main() {
    constexpr std::array types{Scalar::integer, Scalar::boolean};
    constexpr std::array bindings{Binding::let, Binding::val};
    constexpr std::array owners{owner, Identity{"other","billing","Worker"}, Identity{"pkg","other","Worker"}, Identity{"pkg","billing","Other"}};
    std::vector<Field> alphabet;
    for (auto name : {"counter", "other"}) for (auto type : types) for (auto binding : bindings)
        for (bool init : {false,true}) alphabet.push_back({name,type,binding,init});
    for (auto type : types) for (auto binding : bindings) {
        std::vector<Field> fields;
        enumerate({"counter",type,binding,false,false,false},fields,alphabet,4);
        for (auto actual : owners) for (unsigned flags=0; flags<16; ++flags)
            for (bool borrow : {false,true}) for (bool generic : {false,true}) for (bool mut : {false,true})
                compare(actual,flags,{"counter",type,binding,borrow,generic,mut},{{"counter",type,binding,true}});
    }
    require(checked == 281668 && accepted == 9034);
    const Requirement req{"counter",Scalar::integer,Binding::let,false,false,false};
    const Field good{"counter",Scalar::integer,Binding::let,true}, invalid{"counter",Scalar::integer,Binding::let,false};
    std::vector<Field> large(1048576,Field{"other",Scalar::integer,Binding::let,true});
    large.push_back(good);
    compare(owner,3,req,large);
    require(admissible(owner,owner,3,req,large));
    large.push_back(invalid);
    compare(owner,3,req,large);
    require(!admissible(owner,owner,3,req,large));
    require(!admissible(owner,owner,3,{"counter",static_cast<Scalar>(99),Binding::let,false,false,false},{}));
    require(!admissible(owner,owner,3,{"counter",Scalar::integer,static_cast<Binding>(99),false,false,false},{}));
    require(!admissible({"","billing","Worker"},{"","billing","Worker"},3,req,{good}));
    require(!admissible(owner,owner,19,req,{good}));
    // Reject blank owner components and field names, including non-ASCII
    // Java whitespace, even when the forged owner identities agree exactly.
    for (const std::string_view blank : {std::string_view(""), std::string_view(" "),
            std::string_view("\t\r\n"), std::string_view("\x1C\x1F"),
            std::string_view("\xE1\x9A\x80"), std::string_view("\xE2\x80\xA8 "),
            std::string_view("\xE3\x80\x80")}) {
        require(metadata_blank(blank));
        const Identity bad_package{blank,owner.ns,owner.actor};
        const Identity bad_namespace{owner.package,blank,owner.actor};
        const Identity bad_actor{owner.package,owner.ns,blank};
        for (const auto bad : {bad_package,bad_namespace,bad_actor})
            require(!admissible(bad,bad,3,req,{good}));
        const Requirement bad_req{blank,Scalar::integer,Binding::let,false,false,false};
        const Field bad_field{blank,Scalar::integer,Binding::let,true};
        require(!admissible(owner,owner,3,bad_req,{bad_field}));
        require(!admissible(owner,owner,3,req,{good,bad_field}));
    }
    for (unsigned i=0;i<128;++i) {
        const char c = static_cast<char>(i);
        const bool expected=(i>=9 && i<=13) || (i>=28 && i<=32);
        require(metadata_blank(std::string_view(&c,1)) == expected);
    }
    // Java isWhitespace excludes non-breaking spaces and NEL.
    require(!metadata_blank("\xC2\xA0"));
    require(!metadata_blank("\xC2\x85"));
    require(!metadata_blank("\xE2\x80\x87"));
    require(!metadata_blank("\xE2\x80\xAF"));
    require(!metadata_blank(" \xE2\x80\x80 X"));
    std::cout << "SEALED_FIELD_CPP_REFERENCE cases=" << checked << " accepted=" << accepted << " rejected=" << checked-accepted << '\n';
}
