// A library is loaded only if it carries the key the host worked out, and a refused one never runs.
#include "oreslang/runtime/TenantVmGuestLoader.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>

using namespace oreslang::runtime::vm;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::ifstream in(argv[1], std::ios::binary);
    const std::string library{std::istreambuf_iterator<char>(in), {}};
    const std::string text = "0123456789abcdef0123456789ABCDEF", mark("ATTO-ARTIFACT-1\0", 16);
    GuestArtifactKey key{};
    std::copy(text.begin(), text.end(), key.begin());
    const std::string digest = sha256_hex(library.data(), library.size());
    const auto ran = [] { return std::getenv("ATTO_KEY_GUEST_LOADED") != nullptr; };

    // The digest is genuine each time. Only the key is wrong.
    for (std::size_t i = 0; i < key.size(); ++i) {
        GuestArtifactKey other = key;
        other[i] ^= 1;
        CHECK(load_guest_library_with_key(argv[1], digest, other).module == nullptr);
    }
    // No key, a key cut short at the end of the file, and two marks.
    char path[] = "/tmp/atto-artifact-key-XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);
    const std::string cases[] = {"no key here", mark + text.substr(0, 31), mark, library + mark + text};
    for (const std::string& bytes : cases) {
        std::ofstream(path, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        const auto refused = load_guest_library_with_key(path, sha256_hex(bytes.data(), bytes.size()), key);
        CHECK(refused.module == nullptr);
        CHECK(refused.error == "guest library failed its admission check"); // not a later loading error
    }
    // A library whose end is missing, each with its genuine digest. Linux would kill the process.
    for (const std::size_t length : {std::size_t{1}, std::size_t{63}, std::size_t{64}, std::size_t{200}, std::size_t{4096}}) {
        CHECK(length < library.size());
        std::ofstream(path, std::ios::binary | std::ios::trunc).write(library.data(), static_cast<std::streamsize>(length));
        const auto refused = load_guest_library(path, sha256_hex(library.data(), length));
        CHECK(refused.module == nullptr && !refused.error.empty());
#if defined(__linux__)
        CHECK(length < 6 || refused.error == "guest library is cut short");
#endif
    }
    unlink(path);
    CHECK(load_guest_library_with_key(argv[1], std::string(64, '0'), key).module == nullptr); // the digest still counts
    CHECK(!ran());

    const auto loaded = load_guest_library_with_key(argv[1], digest, key);
    CHECK(loaded.error.empty() && loaded.module != nullptr);
    CHECK(ran()); // so the check above would have noticed
    std::puts("ARTIFACT_KEY_PASS");
}
