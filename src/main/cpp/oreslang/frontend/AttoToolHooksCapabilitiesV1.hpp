#pragma once

// atto.tool-hooks.v1 capability manifest (`--instrument-capabilities`).
// Contract: atto-common-source docs/TOOL_HOOKS_V1.md, checked by
// tools/atto-hooks-conform. Each status is what AttoIndexDeclarationsV1.hpp
// emits today (invariant I8: never approximate):
//  - functions and direct calls have exact keys but are position-free, and
//    bodies outside the straight-line scalar profile are declared gaps, so
//    fn.enter and call are `partial` for index;
//  - no statement sites, guards, actor or error records are emitted;
//  - no coverage, profiler, debugger or tracer probes are emitted.
#include <string>
#include <string_view>

namespace oreslang::tool_hooks_v1 {
inline std::string capabilities() {
    constexpr std::string_view index_partial[] = {"fn.enter", "call"};
    constexpr std::string_view unsupported[] = {
        "fn.exit.normal", "fn.exit.throw", "fn.exit.raise", "fn.exit.panic", "fn.exit.cancel",
        "stmt", "branch.arm", "branch.else_implicit", "alloc", "free",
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
        "  \"scope\": \"oreslang-llvmc; index facts cover closed root scalar callables only, are position-free, and export no statement sites or guards; no coverage, profiler, debugger or tracer probes are emitted\",\n"
        "  \"flags\": {\"index\": \"--index-facts-v1 SOURCE UNIT\"},\n"
        "  \"tools\": {\n"
        "    \"index\": {\"modes\": [\"aot\"], \"level\": \"L1\"},\n"
        "    \"coverage\": {\"modes\": [], \"level\": \"L0\"},\n"
        "    \"profiler\": {\"modes\": [], \"level\": \"L0\"},\n"
        "    \"debugger\": {\"modes\": [], \"level\": \"L0\"},\n"
        "    \"tracer\": {\"modes\": [], \"level\": \"L0\"}\n"
        "  },\n"
        "  \"hooks\": {\n";
    for (const auto hook : index_partial)
        out += "    \"" + std::string(hook) + "\": {\"index\": \"partial\", \"*\": \"unsupported\"},\n";
    bool first = true;
    for (const auto hook : unsupported) {
        if (!first) out += ",\n";
        first = false;
        out += "    \"" + std::string(hook) + "\": \"unsupported\"";
    }
    return out + "\n  }\n}\n";
}
} // namespace oreslang::tool_hooks_v1
