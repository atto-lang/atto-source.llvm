#include "oreslang/frontend/ImportCycleWarnings.hpp"
#include <iostream>

int main() {
    using namespace oreslang::frontend;
    ImportEdges e{{"a", {"c","leaf"}}, {"c", {"b"}}, {"b", {"a","x"}},
                  {"x", {"y"}}, {"y", {"x"}}};
    if (import_cycle_warnings(e) != std::vector<std::string>{
            "warning[W-CIRCULAR-IMPORT] a -> c -> b -> a",
            "warning[W-CIRCULAR-IMPORT] x -> y -> x"}) return 1;
    e["b"].erase("a");
    e["x"].clear();
    if (!import_cycle_warnings(e).empty()) return 2;
    e["x"].insert("x");
    return import_cycle_warnings(e).size() != 1;
}
