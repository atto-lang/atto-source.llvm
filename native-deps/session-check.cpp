// Host-side frontend for backends that consume a checked operation sequence.
// Deliberately has no loader or worker entry point.
#include "oreslang/frontend/SourceInput.hpp"
#include "handle_plan.hpp"
#include <iostream>
#include <cstring>

// Compiler-only C interface. The caller owns 196 bytes (65 triples and NUL).
// No output is valid on failure. No heap ownership crosses this boundary.
extern "C" int atto_check_session_v1(int argc, const char *const *argv,
                                     char *out, size_t capacity) noexcept {
    if (!out || capacity < 196) return 1;
    out[0] = 0;
#if defined(__linux__) && !defined(ATTO_TENANT_ONLY)
    using View = std::string_view;
    if (argc != 7 || !argv) return 1;
    for (int i = 1; i < argc; ++i) if (!argv[i]) return 1;
    if (View(argv[1]) != "--native-session-v1" ||
        View(argv[2]) != "regular" || View(argv[3]) != "archive_store" ||
        View(argv[4]) != "session_blocking") return 1;
    const View digest(argv[5]), file(argv[6]);
    if (digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != View::npos ||
        file.size() < 6 || file.front() != '/' || file.substr(file.size()-5) != ".atto") return 1;
    try {
        struct stat info{};
        if (::lstat(argv[6], &info) || !S_ISREG(info.st_mode)) return 1;
        const auto id = ores_source_identity(info);
        const auto source = read_regular_source(argv[6],262144,"limit",nullptr,&id);
        std::string plan;
        if (!atto_native::handle_plan(source,plan)) return 1;
        if (plan.empty() || plan.size() >= 196) return 1;
        std::memcpy(out, plan.c_str(), plan.size() + 1);
        return 0;
    } catch (const std::exception&) { return 1; }
#else
    (void)argc; (void)argv;
    return 1;
#endif
}

#ifndef ATTO_SESSION_LIBRARY
int main(int argc, char **argv) {
    char plan[196];
    if (atto_check_session_v1(argc, argv, plan, sizeof plan)) return 1;
    std::cout << plan << '\n' << std::flush;
    return std::cout ? 0 : 1;
}
#endif
