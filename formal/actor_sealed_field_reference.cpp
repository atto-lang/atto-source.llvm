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
static bool admissible(Identity required, Identity actual, unsigned flags,
                       const Requirement& req, const std::vector<Field>& fields) {
    if (required != actual || required.package.empty() || required.ns.empty() || required.actor.empty()
        || req.name.empty() || flags != 3U || req.borrowed || req.generic
        || (req.binding == Binding::let && req.mutable_referent)
        || (req.type != Scalar::integer && req.type != Scalar::boolean)
        || (req.binding != Binding::let && req.binding != Binding::val)) return false;
    unsigned count = 0;
    bool valid = false;
    for (const auto& field : fields) {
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
    std::cout << "SEALED_FIELD_CPP_REFERENCE cases=" << checked << " accepted=" << accepted << " rejected=" << checked-accepted << '\n';
}
