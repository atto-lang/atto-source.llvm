#include "oreslang/types/StructuralFormalResolution.hpp"
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace oreslang;
using Kind = TypeOnlyDecl::Kind;
static unsigned checks = 0;
static void check(bool ok) { if (!ok) std::abort(); }
template<class F> static void denied(std::string_view expected, F fn) {
    try { fn(); }
    catch (const std::runtime_error& e) {
        if (std::string_view(e.what()).find(expected) == std::string_view::npos) {
            std::cerr << "expected " << expected << ", received " << e.what() << '\n';
            std::abort();
        }
        ++checks;
        return;
    }
    std::cerr << "unexpected acceptance: " << expected << '\n';
    std::abort();
}
static TypeOnlyDecl alias(std::string name, std::string target) {
    TypeOnlyDecl d{};
    d.kind=Kind::Alias; d.name=std::move(name); d.alias_target=std::move(target);
    return d;
}
static Program fixture() {
    Program p{};
    p.type_only_declarations.push_back(alias("Count","int"));
    p.type_only_declarations.push_back(alias("Flag","bool"));
    p.type_only_declarations.push_back(alias("CountAgain","Count"));
    TypeOnlyDecl shape{};
    shape.kind=Kind::Interface; shape.name="Shape";
    shape.fields={{"x","CountAgain"},{"ok","Flag"}};
    p.type_only_declarations.push_back(std::move(shape));
    return p;
}
static Parameter formal() {
    Parameter p{}; p.name="value"; p.structural_contract="Shape"; return p;
}
int main() {
    auto p=fixture();
    auto f=formal();
    auto fields=resolve_readonly_structural_formal(p,f);
    check(fields.size()==2 && fields[0].name=="x" && fields[0].scalar_type==ScalarType::I64 &&
          fields[1].name=="ok" && fields[1].scalar_type==ScalarType::Bool);
    ++checks;
    f.structural_fields=fields;
    check(resolve_readonly_structural_formal(p,f).size()==2); ++checks;
    f.structural_fields[0].scalar_type=ScalarType::Bool;
    denied("STRUCTURAL_STALE_METADATA",[&]{(void)resolve_readonly_structural_formal(p,f);});
    f.structural_fields=fields;
    f.structural_fields.pop_back();
    denied("STRUCTURAL_STALE_METADATA",[&]{(void)resolve_readonly_structural_formal(p,f);});
    f=formal(); f.mode=Parameter::Mode::BorrowMut;
    denied("STRUCTURAL_FORMAL_INVALID",[&]{(void)resolve_readonly_structural_formal(p,f);});
    f=formal(); f.mode=Parameter::Mode::Borrow;
    denied("STRUCTURAL_FORMAL_INVALID",[&]{(void)resolve_readonly_structural_formal(p,f);});
    f=formal(); f.class_name="SomeClass";
    denied("STRUCTURAL_FORMAL_INVALID",[&]{(void)resolve_readonly_structural_formal(p,f);});
    f=formal(); f.structural_contract="Unknown";
    denied("STRUCTURAL_UNKNOWN_INTERFACE",[&]{(void)resolve_readonly_structural_formal(p,f);});
    f.structural_contract="Count";
    denied("STRUCTURAL_UNKNOWN_INTERFACE",[&]{(void)resolve_readonly_structural_formal(p,f);});
    f=formal();
    auto bad=fixture(); bad.type_only_declarations.back().parents.push_back("Base");
    denied("STRUCTURAL_INTERFACE_INHERITANCE_UNSUPPORTED",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.type_only_declarations.back().methods.push_back({"get",{},"int"});
    denied("STRUCTURAL_METHOD_UNSUPPORTED",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.type_only_declarations.back().fields.clear();
    denied("STRUCTURAL_FIELD_BUDGET",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); auto& wide=bad.type_only_declarations.back().fields; wide.clear();
    for (int i=0;i<16;++i) wide.push_back({"f"+std::to_string(i),"int"});
    check(resolve_readonly_structural_formal(bad,f).size()==16); ++checks;
    wide.push_back({"overflow","bool"});
    denied("STRUCTURAL_FIELD_BUDGET",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.type_only_declarations.back().fields[1].name="x";
    denied("STRUCTURAL_DUPLICATE_FIELD",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.type_only_declarations.back().fields[0].type_name="string";
    denied("STRUCTURAL_FIELD_TYPE_UNSUPPORTED",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.type_only_declarations[0].alias_target="CountAgain";
    denied("STRUCTURAL_ALIAS_CYCLE",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.type_only_declarations[0].constraints.push_back({});
    denied("STRUCTURAL_CONSTRAINED_ALIAS_UNSUPPORTED",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.type_only_declarations.push_back(alias("Count","bool"));
    denied("STRUCTURAL_CATALOG_COLLISION",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.classes.emplace_back(); bad.classes.back().name="Shape";
    denied("STRUCTURAL_CATALOG_COLLISION",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    bad=fixture(); bad.type_only_declarations[0].alias_target="a0";
    for(int i=0;i<129;++i) bad.type_only_declarations.push_back(alias("a"+std::to_string(i),i==128?"int":"a"+std::to_string(i+1)));
    denied("STRUCTURAL_ALIAS_DEPTH_BUDGET",[&]{(void)resolve_readonly_structural_formal(bad,f);});
    denied("STRUCTURAL_DECLARATION_LOWERING_PENDING",[&]{reject_unlowered_structural_metadata(p);});
    p.functions.emplace_back(); p.functions.back().parameters.push_back(f);
    denied("STRUCTURAL_FORMAL_LOWERING_PENDING",[&]{reject_unlowered_structural_metadata(p);});
    p.functions.back().parameters.back().structural_fields={{"fake",ScalarType::Bool}};
    denied("STRUCTURAL_STALE_METADATA",[&]{reject_unlowered_structural_metadata(p);});
    p=Program{}; p.functions.emplace_back(); p.functions.back().parameters.emplace_back();
    p.functions.back().parameters.back().name="ordinary";
    reject_unlowered_structural_metadata(p); ++checks;
    p.functions.back().parameters.back().structural_fields={{"fake",ScalarType::I64}};
    denied("STRUCTURAL_FORMAL_INVALID",[&]{reject_unlowered_structural_metadata(p);});
    p=fixture(); p.actors.emplace_back(); p.actors.back().on_message.parameters.push_back(f);
    denied("STRUCTURAL_FORMAL_LOWERING_PENDING",[&]{reject_unlowered_structural_metadata(p);});
    check(checks==27);
    std::cout << "STRUCTURAL_FORMAL_RESOLUTION_PASS checks=" << checks << '\n';
}
