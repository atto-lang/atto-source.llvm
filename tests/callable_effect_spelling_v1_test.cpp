#include "oreslang/types/CallableEffectSpellingV1.hpp"
#include <iostream>
#include <vector>
using namespace oreslang::effect_spelling_v1;
void check(bool ok) { if (!ok) throw std::runtime_error("spelling mismatch"); }
void reject(const std::vector<Spelling>& row) {
    try { (void)normalize(row); }
    catch (const std::invalid_argument& e) {
        check(std::string_view(e.what()).starts_with("E_EFFECT_HEADER:")); return;
    }
    throw std::runtime_error("invalid spelling accepted");
}
int main() {
    const std::array<std::string_view,12> lower{"throws","raises","panics","suspends",
        "blocking","allocates","locks","spawns","sends","receives","nondeterministic","unsafe"};
    const std::array<std::string_view,12> upper{"Throws","Raises","Panics","Suspends",
        "Blocking","Allocates","Locks","Spawns","Sends","Receives","Nondeterministic","Unsafe"};
    unsigned checks=0, duplicates=0;
    for (unsigned mask=0; mask<4096; ++mask) {
        std::vector<Spelling> a,b,mixed;
        for (unsigned i=0; i<12; ++i) if (mask & (1u<<i)) {
            a.push_back({Form::Trailing,lower[i]}); b.push_back({Form::Annotation,upper[i]});
            mixed.push_back(i==3 ? Spelling{Form::Prefix,"susp"} : i%2 ? b.back() : a.back());
        }
        for (const auto* row : {&a,&b,&mixed}) { check(normalize(*row)==mask); ++checks; }
        for (const auto e : b) { auto invalid=a; invalid.push_back(e); reject(invalid); ++duplicates; }
    }
    for (const auto token : {"susp","suspends","async","⧖","∂"}) {
        check(normalize(std::array{Spelling{Form::Prefix,token}})==8);
        reject({{Form::Prefix,token},{Form::Trailing,"susp"}});
    }
    for (const auto e : {Spelling{Form::Annotation,"suspends"},Spelling{Form::Trailing,"Suspends"},
        Spelling{Form::Prefix,"locks"},Spelling{Form::Annotation,"Unknown"},
        Spelling{Form::Trailing,"suspends "},Spelling{Form::Trailing,""},
        Spelling{Form::Annotation,"Throws(Error)"},Spelling{static_cast<Form>(99),"Locks"}}) reject({e});
    check(checks==12288 && duplicates==24576);
    std::cout << "HOST_ONLY rows=" << checks << " duplicate_controls=" << duplicates << '\n';
}
