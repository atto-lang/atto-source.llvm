#pragma once

// atto.tool-hooks.v1 capability manifest (`--instrument-capabilities`).
// Contract: atto-common-source docs/TOOL_HOOKS_V1.md, checked by
// tools/atto-hooks-conform. Each status is what AttoIndexDeclarationsV1.hpp
// emits today (invariant I8: never approximate):
//  - functions and direct calls have exact keys but are position-free, and
//    bodies outside the straight-line scalar profile are declared gaps, so
//    fn.enter and call are `partial` for index;
//  - no statement sites, guards, actor or error records are emitted;
//  - no profiler, debugger or tracer probes are emitted;
//  - --coverage-ir-v1 counts entries, statements and branch outcomes, and
//    refuses every source with a construct it does not count. It has no error
//    or cleanup hooks, so coverage stays at L1.
#include <string>
#include <string_view>

namespace oreslang::tool_hooks_v1 {
inline std::string capabilities() {
    constexpr std::string_view covered[] = {"stmt", "branch.arm", "branch.else_implicit"};
    constexpr std::string_view unsupported[] = {
        "fn.exit.normal", "fn.exit.throw", "fn.exit.raise", "fn.exit.panic", "fn.exit.cancel",
        "alloc", "free",
        "actor.spawn", "actor.send", "actor.receive", "actor.exit", "actor.restart",
        "task.suspend", "task.resume",
        "error.throw", "error.raise", "error.catch", "error.recover",
        "cleanup.defer", "cleanup.finally",
        "boundary.http", "boundary.tcp", "boundary.file", "boundary.db"};
    std::string out =
        "{\n"
        "  \"schema\": \"atto.tool-hooks.capabilities.v1\",\n"
        "  \"backend\": \"atto-source.llvm\",\n"
        "  \"compiler_version\": \"llvm-index-pilot-v1\",\n"
        "  \"contract\": \"atto.tool-hooks.v1\",\n"
        "  \"scope\": \"oreslang-llvmc; index facts cover closed root scalar callables only, are position-free, and export no statement sites or guards; coverage adds AOT counters to the host IR of one closed source of functions (no actors, classes, modules, imports, tasks, defer, throw, match or if expressions) and refuses anything else with E_COVERAGE_UNSUPPORTED; no profiler, debugger or tracer probes are emitted\",\n"
        "  \"flags\": {\"index\": \"--index-facts-v1 SOURCE UNIT\", \"coverage\": \"--coverage-ir-v1 SOURCE UNIT MAP.json\"},\n"
        "  \"tools\": {\n"
        "    \"index\": {\"modes\": [\"aot\"], \"level\": \"L1\"},\n"
        "    \"coverage\": {\"modes\": [\"aot\"], \"level\": \"L1\"},\n"
        "    \"profiler\": {\"modes\": [], \"level\": \"L0\"},\n"
        "    \"debugger\": {\"modes\": [], \"level\": \"L0\"},\n"
        "    \"tracer\": {\"modes\": [], \"level\": \"L0\"}\n"
        "  },\n"
        "  \"hooks\": {\n";
    out += "    \"fn.enter\": {\"index\": \"partial\", \"coverage\": \"supported\", \"*\": \"unsupported\"},\n"
           "    \"call\": {\"index\": \"partial\", \"*\": \"unsupported\"},\n";
    for (const auto hook : covered)
        out += "    \"" + std::string(hook) + "\": {\"coverage\": \"supported\", \"*\": \"unsupported\"},\n";
    bool first = true;
    for (const auto hook : unsupported) {
        if (!first) out += ",\n";
        first = false;
        out += "    \"" + std::string(hook) + "\": \"unsupported\"";
    }
    return out + "\n  }\n}\n";
}
} // namespace oreslang::tool_hooks_v1
