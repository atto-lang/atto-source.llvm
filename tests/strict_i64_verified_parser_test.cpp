#include "oreslang/frontend/Parser.hpp"
#include "oreslang/frontend/VerifiedI64Range.hpp"
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

int main() {
    using namespace oreslang;
    const std::string pre = "define dimension Time; define unit Second: Time; type Bounded = int where self >= 1 and self <= 42; ";
    auto main_source = [](std::string_view e) {
        return "pub fnc main() -> int { return " + std::string(e) + "; }";
    };
    auto reject = [](std::string_view source, std::string_view code) {
        try { (void)parse_verified_strict_i64(source); }
        catch (const std::exception& e) {
            if (std::string_view(e.what()).find(code) != std::string_view::npos) return;
            throw;
        }
        throw std::runtime_error("strict source unexpectedly admitted: " + std::string(source));
    };
    for (auto body : {main_source("40+2"),main_source("Integer.div_trunc(84, 2)"),main_source("42 as Bounded"),
            "fnc f(Bounded x) -> int { return x+1; } "+main_source("f(41)"),
            main_source("-9223372036854775808")}) {
        auto program=parse_verified_strict_i64(pre+body);
        if(program.functions.empty()) throw std::runtime_error("missing lowered function");
    }
    for (auto body : {main_source("Integer.div_trunc(42, 0)"),main_source("Integer.div_trunc(-9223372036854775808, -1)"),
            main_source("9223372036854775807+1"),main_source("(9223372036854775807+1)*0"),
            "fnc f(int x) -> int { return -x; } "+main_source("f(-42)"),
            "fnc f(int x) -> int { return x+1; } "+main_source("f(41)"),
            "fnc f(int x) -> Bounded { return x as Bounded; } "+main_source("f(42)"),
            std::string("pub fnc main() -> int { val int x = 9223372036854775807+1; return 42; }")})
        reject(pre+body,"E_VERIFY_UNPROVEN:");
    for (auto body : {main_source("84 / 2"),main_source("42/0"),
            "fnc f(Bounded x) -> int { return 84 / x; } "+main_source("f(41)")})
        reject(pre+body,"E_INT_DIVISION:");
    // The ordinary refinement profile has i32, and the same rule.
    for (std::string_view value : {"a / b", "a / 2"}) {
        bool refused=false;
        try { (void)parse_program("type Narrow = i32 where self > 0; pub fnc main() -> int { val Narrow a = 42; val Narrow b = 2; return "+std::string(value)+"; }"); }
        catch (const std::exception& e) { refused=std::string_view(e.what()).find("E_INT_DIVISION:")!=std::string_view::npos; if(!refused) throw; }
        if(!refused) throw std::runtime_error("i32 division unexpectedly admitted");
    }
    const std::string header="fnc f(int x) -> int requires x >= 1 requires x <= 42";
    for(std::string_view body:{" { return Integer.div_trunc(84, x); }","\nbegin return Integer.div_trunc(84, x); end"," :: return Integer.div_trunc(84, x); end","\n:: return Integer.div_trunc(84, x); end"})
        (void)parse_verified_strict_i64(pre+header+std::string(body)+" "+main_source("f(2)"));
    // Contract annotations carry the same facts as the clauses; 0 and -1 may be excluded.
    (void)parse_verified_strict_i64(pre+"@requires(x != 0) fnc f(int x) -> int { return Integer.div_trunc(84, x); } "+main_source("f(2)"));
    (void)parse_verified_strict_i64(pre+"@requires(x >= 1) @requires(x <= 41) @ensures(result <= 42) fnc f(int x) -> int { return x+1; } "+main_source("f(2)"));
    reject(pre+"@requires(x != 0) fnc f(int x) -> int { return Integer.div_trunc(84, x); } "+main_source("f(0)"),"E_");
    reject(pre+"fnc f(int x) -> int requires x != 7 { return x; } "+main_source("f(2)"),"E_REFINEMENT_CONTRACT:");
    reject(pre+"@requires(x >= 1 x) fnc f(int x) -> int { return x; } "+main_source("f(2)"),"E_REFINEMENT_CONTRACT:");
    reject(pre+"@ensures(result <= 1) fnc f(int x) -> int { return 2; } "+main_source("f(2)"),"E_REFINEMENT_POSTCONDITION:");
    // Same-line `begin` after a contract is refused, and closers must match their opener.
    reject(pre+header+" begin return Integer.div_trunc(84, x); end "+main_source("f(2)"),"E_SYNTAX:");
    reject(pre+header+" { return x; end "+main_source("f(2)"),"E_SYNTAX:");
    reject(pre+header+" :: return x; } "+main_source("f(2)"),"E_SYNTAX:");
    // Integer.div_trunc takes two values of one integer type (atto-spec #1289).
    auto narrow = [](std::string_view body) {
        return "type Narrow = i32 where self > 0; pub fnc main() -> int { " + std::string(body) + " }";
    };
    for (std::string_view body : {"val Narrow a = 85; val Narrow b = 2; return Integer.div_trunc(a, b);",
            "val Narrow a = 85; return Integer.div_trunc(a, 2);", "val Narrow a = 85; return Integer.div_trunc(a, -2);",
            "val Narrow b = 2; return Integer.div_trunc(85, b);", "val int a = 85; val int b = 2; return Integer.div_trunc(a, b);"})
        (void)parse_program(narrow(body));
    for (auto [body, code] : {std::pair<std::string_view, std::string_view>
            {"val Narrow a = 85; val int b = 2; return Integer.div_trunc(a, b);", "one integer type"},
            {"val int a = 85; val Narrow b = 2; return Integer.div_trunc(a, b);", "one integer type"},
            {"val Narrow a = 85; return Integer.div_trunc(a, 4294967296);", "E_I32_RANGE:"}}) {
        bool refused=false;
        try { (void)parse_program(narrow(body)); }
        catch (const std::exception& e) { refused=std::string_view(e.what()).find(code)!=std::string_view::npos; if(!refused) throw; }
        if(!refused) throw std::runtime_error("mixed integer types unexpectedly admitted: "+std::string(body));
    }
    reject(main_source("42"),"E_VERIFY_UNSUPPORTED:");
    reject(pre+"type Narrow = i32 where self > 0; "+main_source("42"),"E_VERIFY_UNSUPPORTED:");
    for(std::string_view source:{"fnc f(int x) -> int { if x != 0 { return Integer.div_trunc(42, x); } return 0; } pub fnc main() -> int { return f(1); }",
            "fnc f(int x) -> int { if x != 0 && Integer.div_trunc(42, x) > 0 { return 1; } return 42; } pub fnc main() -> int { return f(0); }",
            "fnc f(int x) -> int { if x == 0 || Integer.div_trunc(42, x) > 0 { return 42; } return 0; } pub fnc main() -> int { return f(0); }",
            "fnc f(int x) -> int { if x != 0 && x != -1 { return Integer.div_trunc(-9223372036854775808, x); } return 0; } pub fnc main() -> int { return f(2); }",
            "fnc f(int x) -> int { if !(x == 0) { return Integer.div_trunc(42, x); } else { return 42; } } pub fnc main() -> int { return f(0); }",
            "fnc f(int x) -> int { if x < 0 || x > 0 { return Integer.div_trunc(42, x); } return 0; } pub fnc main() -> int { return f(-1); }"}) {
        auto program=parse_verified_strict_i64(pre+std::string(source));
        if(program.functions.empty())throw std::runtime_error("missing lowered conditional");
    }
    for(std::string_view source:{"fnc f(int x) -> int { if Integer.div_trunc(42, x) > 0 && x != 0 { return 42; } return 0; } pub fnc main() -> int { return f(1); }",
            "fnc f(int x) -> int { if x != 0 { return Integer.div_trunc(-9223372036854775808, x); } return 0; } pub fnc main() -> int { return f(2); }",
            "fnc f(int x) -> int { if x != 0 || Integer.div_trunc(42, x) > 0 { return 42; } return 0; } pub fnc main() -> int { return f(0); }",
            "fnc f(int x, int y) -> int { if x != 0 { return Integer.div_trunc(42, y); } return 0; } pub fnc main() -> int { return f(1,1); }",
            "fnc f(int x) -> int { if x != 0 || x == 0 { return Integer.div_trunc(42, x); } return 0; } pub fnc main() -> int { return f(1); }"})reject(pre+std::string(source),"E_VERIFY_UNPROVEN:");
    for (std::string_view body : {
        "type Small = int where self >= 1 and self <= 21; fnc f(Small n) -> Bounded { val a=n+n; return a; } pub fnc main() -> int { return f(21); }",
        "pub fnc main() -> int { let int x = 1; set x <- 42; return x; }",
        "pub fnc main() -> int { let Bounded x = 1; while x < 42 { set x <- x+1; } return x; }",
        "pub fnc main() -> int { let int x = 42; while x > 0 { set x <- x-1; } return x+42; }",
        "pub fnc main() -> int { let int x = 0; while x < 21 { set x <- x+1; } while x < 42 { set x <- x+1; } return x; }"
    }) (void)parse_verified_strict_i64(pre+std::string(body));
    reject(pre+"pub fnc main() -> int { let int x = 1; set x <- 0; return Integer.div_trunc(42, x); }","E_VERIFY_UNPROVEN:");
    reject(pre+"pub fnc main() -> int { let int x = 0; while x >= 0 { set x <- x+1; } return x; }","E_VERIFY_UNPROVEN:");
    reject(pre+"pub fnc main() -> int { let Bounded x = 1; while x <= 42 { set x <- x+1; } return x; }","E_REFINEMENT_BINDING:");
    reject(pre+"pub fnc main() -> int { let int x = 1; while x > 0 { set x <- x-1; } return Integer.div_trunc(42, x); }","E_VERIFY_UNPROVEN:");
    reject(pre+"pub fnc main() -> int { val a=1; set a <- 0; return a; }","E_VERIFY_UNSUPPORTED:");
    reject(pre+"pub fnc main() -> int { val a=a; return 42; }","E_REFINEMENT_NAME:");
    reject(pre+"pub fnc main() -> int { val a=9223372036854775807+1; return 42; }","E_VERIFY_UNPROVEN:");
    (void)parse_verified_strict_i64(pre+"pub fnc main() -> int { let int x=0; while x < 42 { set x <- x+1; set x <- x+1; } return x; }");
    reject(pre+"pub fnc main() -> int { let Bounded x=1; while x < 42 { set x <- x+1; set x <- x+1; } return x; }","E_REFINEMENT_BINDING:");
    // Compound dimensions belong to the ordinary refinement profile.
    const std::string units="define dimension Length; define dimension Time; define unit Meter: Length; define unit Second: Time; ";
    const std::string speed="define dimension Speed = Length / Time; define unit Mps: Speed; "
        "type Distance = int where units in Meter and self >= 0 and self <= 100; type Elapsed = int where units in Second and self >= 1 and self <= 10; "
        "type Velocity = int where units in Mps and self >= 0 and self <= 10; ";
    auto outcome=[](const std::string& source) {
        try { (void)parse_program(source); return std::string(); }
        catch (const std::exception& e) { return std::string(e.what()); }
    };
    auto expect=[&](const std::string& source,std::string_view code) {
        const auto seen=outcome(source);
        if (code.empty() ? !seen.empty() : seen.find(code) == std::string::npos)
            throw std::runtime_error("compound dimension: " + source + " gave '" + seen + "'");
    };
    expect(units+speed+"fnc rate(Velocity v, Elapsed t) -> Distance { return v*t; } "+main_source("42"),"");
    // A bare number is not a speed.
    expect(units+speed+"fnc rate(Velocity v) -> Velocity requires v <= 10 { return v; } "+main_source("42"),"E_UNIT_DIMENSION:");
    expect(units+speed+"fnc rate(Velocity v, Elapsed t) -> Distance { return v+t; } "+main_source("42"),"E_UNIT_DIMENSION:");
    expect(units+"define dimension Same = Length; "+main_source("42"),"E_UNIT_DIMENSION:");
    expect(units+"define dimension Ratio = Length / Length; "+main_source("42"),"E_UNIT_DIMENSION:");
    expect(units+"define dimension Forward = Mass * Length; "+main_source("42"),"E_UNIT_NAME:");
    reject(units+"define dimension Speed = Length / Time; "+main_source("42"),"E_VERIFY_UNSUPPORTED:");
    std::cout << "PASS strict i64 real parser and validators; no native guest claim\n";
}
