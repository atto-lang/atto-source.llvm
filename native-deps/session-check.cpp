// Host-side frontend for backends that consume a checked operation sequence.
// Deliberately has no loader or worker entry point.
#include "oreslang/frontend/SourceInput.hpp"
#include "handle_plan.hpp"
#include <iostream>

int main(int argc, char **argv) {
#if defined(__linux__) && !defined(ATTO_TENANT_ONLY)
    using View = std::string_view;
    if (argc != 7 || View(argv[1]) != "--native-session-v1" ||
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
        std::cout << plan << '\n' << std::flush;
        return std::cout ? 0 : 1;
    } catch (const std::exception&) { return 1; }
#else
    (void)argc; (void)argv;
    return 1;
#endif
}
