// Compiler only. No launcher or package resolution is linked into the checker.
#include "oreslang/frontend/NativeDependencyV1.hpp"

extern "C" int atto_check_buffer_v1(int argc, const char *const *argv) noexcept {
#if defined(__linux__) && !defined(ATTO_TENANT_ONLY)
    using View = std::string_view;
    if (argc != 8 || !argv) return 1;
    for (int i = 1; i < argc; ++i) if (!argv[i]) return 1;
    if (View(argv[1]) != "--native-dep-v1" || View(argv[2]) != "regular" ||
        View(argv[7]) != "bytes->bytes") return 1;
    const View file(argv[6]);
    if (file.size() < 6 || file.front() != '/' || file.substr(file.size()-5) != ".atto")
        return 1;
    try {
        struct stat info{};
        if (::lstat(argv[6], &info) || !S_ISREG(info.st_mode)) return 1;
        const auto id = ores_source_identity(info);
        const auto source = read_regular_source(argv[6], 262144, "limit", nullptr, &id);
        require_valid_source_utf8(source);
        oreslang::native_dep_v1::Parser(source).check_buffer(argv[3], argv[4], argv[5]);
        return 0;
    } catch (...) { return 1; }
#else
    (void)argc; (void)argv;
    return 1;
#endif
}

#ifndef ATTO_BUFFER_LIBRARY
int main(int argc, char **argv) {
    if (atto_check_buffer_v1(argc, argv)) return 1;
    // All fields have been checked for canonical ASCII spelling.
    std::cout << "bytes->bytes " << argv[3] << ' ' << argv[4] << ' ' << argv[5]
              << '\n' << std::flush;
    return std::cout ? 0 : 1;
}
#endif
