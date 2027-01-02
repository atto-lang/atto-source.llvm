// Compile using build_lexer_diagnostics_v4.py. Rejection-only native lexer probe.
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>
#include <openssl/sha.h>
#include "ChannelGuestGate.hpp"
#include "PortableUnicodeIdentifier.hpp"
#include "PrimitiveSpelling.hpp"
#include "pipe_template_segments_v1.hpp"

namespace oreslang {
namespace {
#include "lexer.inc"
}
}

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view sha(argv[1]);
    if (sha.size() != 40 || sha.find_first_not_of("0123456789abcdef") != sha.npos ||
        sha.find_first_not_of('0') == sha.npos) return 2;
    std::array<char,65537> buf{};
    std::cin.read(buf.data(), buf.size());
    const std::string_view source(buf.data(), std::cin.gcount());
    if (std::cin.bad() || source.size() == buf.size() || source.starts_with("\xef\xbb\xbf")
        || source.find('\0') != source.npos) return 2;
    for (std::size_t i=0; i<source.size();) {
        const auto ch=oreslang::frontend::unicode_at(source,i);
        if (!ch.width) return 2;
        i+=ch.width;
    }
    try {
        oreslang::Lexer lexer(source);
        while (lexer.next().kind != oreslang::Kind::End) {}
    } catch (const oreslang::LexicalDiagnostic& d) {
        const std::string_view code(d.code);
        if (code!="E_REMOVED_RT_FAIL" && code!="E_BANG_KEYWORD_WHITESPACE") return 2;
        unsigned char digest[SHA256_DIGEST_LENGTH];
        if (!SHA256(reinterpret_cast<const unsigned char*>(source.data()),source.size(),digest)) return 2;
        std::string hash;
        for (auto b : digest) {
            hash+="0123456789abcdef"[b>>4];
            hash+="0123456789abcdef"[b&15];
        }
        std::cout << R"({"schema":"atto-compiler-diagnostics-v4","unit":"main.atto","compiler":"atto-source.llvm",)"
            << R"("compiler_version":"lexer-v4","compiler_git_sha":")" << sha
            << R"(","source_sha256":")" << hash
            << R"(","backend":"llvm","target":"native","outcome":"rejected","profile_compliance":"NOT_VERIFIED",)"
            << R"("diagnostics":[{"phase":"lex","category":"syntax","severity":"error","code":")" << code
            << R"(","message":")" << (code=="E_REMOVED_RT_FAIL" ? "use typed throw! or raise!" : "whitespace required after bang keyword")
            << R"(","primary_span":{"start_byte":)" << d.start_byte << R"(,"end_byte":)" << d.end_byte
            << R"(},"related":[],"rule":null,"expected":null,"actual":null,"fixes":[]}]})" << '\n';
        return std::cout ? 1 : 2;
    } catch (const std::runtime_error&) {
        return 2;
    }
    return 2;
}
