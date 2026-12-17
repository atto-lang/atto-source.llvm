// Native host metadata test; no compiler guest execution is implied.
#include "oreslang/frontend/IndexUnitPathV1.hpp"

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using oreslang::index_facts_v1::json_unit;
using oreslang::index_facts_v1::logical_unit;

bool allowed_scalar(std::uint32_t c) {
    return c >= 32 && !(c >= 127 && c <= 159) &&
           !(c >= 0xd800 && c <= 0xdfff) && c <= 0x10ffff &&
           c != 58 && c != 92;
}

std::string encode(std::uint32_t c) {
    if (c < 128) return {static_cast<char>(c)};
    if (c < 2048) return {static_cast<char>(192 + c / 64),
                          static_cast<char>(128 + c % 64)};
    if (c < 65536) return {static_cast<char>(224 + c / 4096),
                           static_cast<char>(128 + c / 64 % 64),
                           static_cast<char>(128 + c % 64)};
    return {static_cast<char>(240 + c / 262144),
            static_cast<char>(128 + c / 4096 % 64),
            static_cast<char>(128 + c / 64 % 64),
            static_cast<char>(128 + c % 64)};
}

// The only complete UTF-8 strings of length two are two ASCII
// characters or one valid two-byte scalar. No production decoder used.
bool allowed_pair(unsigned a, unsigned b) {
    if (a < 128 && b < 128)
        return allowed_scalar(a) && allowed_scalar(b) && !(a == 47 && b == 47);
    if (a >= 194 && a <= 223 && b >= 128 && b <= 191)
        return allowed_scalar((a - 192) * 64 + b - 128);
    return false;
}

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}

template<class Predicate>
bool census(Predicate predicate) {
    for (std::uint32_t c = 0; c <= 0x10ffff; ++c)
        if (predicate("src/x" + encode(c) + "y.atto") != allowed_scalar(c))
            return false;
    for (unsigned a = 0; a < 256; ++a)
        for (unsigned b = 0; b < 256; ++b)
            if (predicate("src/x" + std::string{static_cast<char>(a), static_cast<char>(b)} +
                          "y.atto") != allowed_pair(a, b))
                return false;
    return true;
}
} // namespace

int main() {
    try {
        require(census(logical_unit), "native logical-unit census mismatch");
        for (std::string_view s : {"", "../main.atto", "/main.atto", "src//main.atto",
                                   "src/./main.atto", "src/a:b.atto", "src/"})
            require(!logical_unit(s), "malformed path admitted");
        require(logical_unit("main.ores"), "non-.atto logical key rejected");
        require(logical_unit(std::string(4096, 'x')), "long logical key rejected");
        require(json_unit("src/日本.atto") == "\"src/日本.atto\"", "Unicode JSON mismatch");
        require(json_unit("src/π.atto") == "\"src/π.atto\"", "Unicode JSON mismatch");
        require(json_unit("src/\"quote\".atto") == "\"src/\\\"quote\\\".atto\"",
                "JSON quote escaping mismatch");
        require(json_unit("src/space name.atto") == "\"src/space name.atto\"",
                "JSON space mismatch");
        bool rejected = false;
        try { (void)json_unit("../invalid"); }
        catch (const std::runtime_error&) { rejected = true; }
        require(rejected, "invalid JSON unit admitted");

        // Deliberately defective implementations must fail the same census.
        require(!census([](std::string_view) { return true; }), "accept-all mutant survived");
        require(!census([](std::string_view) { return false; }), "reject-all mutant survived");
        require(!census([](std::string_view s) {
            return logical_unit(s) || s.find('\0') != std::string_view::npos;
        }), "control-character omission mutant survived");
        require(!census([](std::string_view s) {
            return logical_unit(s) || s.find("//") != std::string_view::npos;
        }), "empty-component omission mutant survived");
        std::cout << "NATIVE_INDEX_UNIT_PATH_PASS scalar=1114112 pairs=65536 "
                     "boundary=9 json=5 mutants=4\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
