#pragma once
#include "PrimitiveSpelling.hpp"
#include "oreslang/frontend/SourceInput.hpp"
#include "../../../../../native-deps/handle_plan.hpp"
#include <charconv>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace oreslang::native_dep_v1 {

// Deliberately closed profile. Only validated identifiers and canonical
// decimal i64 constants may enter the generated IR.
class Parser {
    std::string_view rest;
    [[noreturn]] static void reject() { throw std::invalid_argument("E_NATIVE_SOURCE"); }
    static bool digit(char c) { return c >= '0' && c <= '9'; }
    static bool letter(char c) { return (c >= 'a' && c <= 'z') || c == '_'; }
    void skip() {
        for (;;) {
            const auto n = rest.find_first_not_of(" \t\r\n\f\v");
            if (n == rest.npos) { rest = {}; return; }
            rest.remove_prefix(n);
            if (rest.substr(0,2) == "//") {
                const auto end = rest.find_first_of("\r\n");
                const auto comment = rest.substr(0,end);
                const auto start = comment.find_first_not_of(" \t\f\v",2);
                if (start != comment.npos && comment.substr(start).find("oreslang:checked-i64") == 0)
                    reject();
                if (end == rest.npos) { rest = {}; return; }
                rest.remove_prefix(end);
            } else if (rest.substr(0,2) == "/*") {
                rest.remove_prefix(2);
                unsigned depth = 1;
                while (depth) {
                    if (rest.empty()) reject();
                    if (rest.substr(0,2) == "/*") {
                        if (++depth > 64) reject();
                        rest.remove_prefix(2);
                    } else if (rest.substr(0,2) == "*/") {
                        --depth;
                        rest.remove_prefix(2);
                    } else rest.remove_prefix(1);
                }
            } else return;
        }
    }
    void take(std::string_view word) {
        skip();
        if (word == "int") {
            std::size_t n = 0;
            while (n < rest.size() && (letter(rest[n]) || digit(rest[n]))) ++n;
            if (oreslang::frontend::canonical_primitive(rest.substr(0, n)) != word) reject();
            rest.remove_prefix(n);
            return;
        }
        if (rest.substr(0, word.size()) != word) reject();
        rest.remove_prefix(word.size());
        if (letter(word.back()) && !rest.empty() && (letter(rest.front()) || digit(rest.front())))
            reject();
    }
    std::string name() {
        skip();
        if (rest.empty() || !letter(rest.front())) reject();
        std::size_t n = 1;
        while (n < rest.size() && (letter(rest[n]) || digit(rest[n]))) ++n;
        if (n > 63) reject();
        std::string id(rest.substr(0,n));
        rest.remove_prefix(n);
        for (auto keyword : {"unsafe","mut","susp","suspends","main","int","pub","fnc","import",
                             "from","return","const","let","val"})
            if (oreslang::frontend::canonical_primitive(id) == keyword) reject();
        return id;
    }
    std::int64_t scalar() {
        skip();
        std::string text;
        if (rest.substr(0,1) == "-") { take("-"); text = "-"; skip(); }
        if (rest.empty() || !digit(rest.front())) reject();
        std::size_t n = 0;
        while (n < rest.size() && (digit(rest[n]) || rest[n] == '_')) {
            if (n >= 64) reject();
            if (rest[n] == '_') {
                if (n + 1 == rest.size() || !digit(rest[n+1])) reject();
            } else text += rest[n];
            ++n;
        }
        rest.remove_prefix(n);
        std::int64_t result = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, result);
        if (parsed.ec != std::errc{} || parsed.ptr != end) reject();
        return result;
    }
    static void validate_grant(std::string_view pkg, std::string_view digest) {
        if (pkg.empty() || !letter(pkg.front()) || pkg.size() > 63 ||
            pkg.find_first_not_of("abcdefghijklmnopqrstuvwxyz_0123456789") != pkg.npos ||
            digest.size() != 64 || digest.find_first_not_of("0123456789abcdef") != digest.npos)
            reject();
    }
    struct Call { bool bytes; std::int64_t a, b; };
    Call parse_call(std::string_view pkg, std::string_view symbol, bool buffer) {
        take("import");
        const auto alias = name();
        take("from");
        take("\"native:" + std::string(pkg) + "\"");
        for (auto word : {";","pub","fnc","main","("}) take(word);
        skip();
        const bool bytes = rest.substr(0,1) != ")";
        std::string parameter;
        if (bytes) {
            take("Bytes");
            parameter = name();
            if (parameter == alias) reject();
        }
        if (buffer && !bytes) reject();
        take(")");
        take(":");
        take(buffer ? "Bytes" : "int");
        take("{");
        take("return");
        if (name() != alias) reject();
        take(".");
        if (name() != symbol || symbol == "try_publish") reject();
        take("(");
        std::int64_t a = 0, b = 0;
        if (bytes) {
            if (name() != parameter) reject();
        } else {
            a = scalar();
            take(",");
            b = scalar();
        }
        for (auto word : {")",";","}"}) take(word);
        skip();
        if (!rest.empty()) reject();
        return {bytes, a, b};
    }
public:
    explicit Parser(std::string_view input) : rest(input) {
        if (input.size() > 262144) reject();
        for (unsigned char c : input) if (!c || c >= 127 || c == 27) reject();
    }
    // Hosted backends validate the complete call without generating any IR.
    void check_buffer(std::string_view pkg, std::string_view symbol, std::string_view digest) {
        validate_grant(pkg, digest);
        parse_call(pkg, symbol, true);
    }
    std::string emit(std::string_view pkg, std::string_view symbol, std::string_view digest, bool session = false, bool buffer = false) {
        if (session && buffer) reject();
        validate_grant(pkg, digest);
        std::ostringstream ir;
        auto constant = [&](const char *key, std::string_view value) {
            ir << '@' << key << " = private constant [" << (value.size()+1)
               << " x i8] c\"" << value << "\\00\"\n";
        };
        if (session) {
            std::string plan;
            if (pkg != "archive_store" || symbol != "session_blocking" ||
                !atto_native::handle_plan(rest,plan) || plan.empty() || plan.size() > 1024 ||
                plan.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != plan.npos)
                reject();
            constant("pkg",pkg);
            constant("symbol",symbol);
            constant("digest",digest);
            constant("plan",plan);
            ir << "declare i32 @atto_native_launch_session(i32, ptr, ptr, ptr, ptr, ptr)\n"
                  "define i32 @main(i32 %argc, ptr %argv) {\n"
                  "  %status = call i32 @atto_native_launch_session(i32 %argc, ptr %argv, ptr @pkg, ptr @symbol, ptr @digest, ptr @plan)\n"
                  "  ret i32 %status\n}\n";
            return ir.str();
        }
        const auto [bytes, a, b] = parse_call(pkg, symbol, buffer);
        constant("pkg",pkg);
        constant("symbol",symbol);
        constant("digest",digest);
        if (bytes) {
            const char *callee = buffer ? "@atto_native_launch_buffer" : "@atto_native_launch_bytes";
            ir << "declare i32 " << callee << "(i32, ptr, ptr, ptr, ptr)\n"
                  "define i32 @main(i32 %argc, ptr %argv) {\n"
                  "  %status = call i32 " << callee << "(i32 %argc, ptr %argv, ptr @pkg, ptr @symbol, ptr @digest)\n"
                  "  ret i32 %status\n}\n";
            return ir.str();
        }
        ir << "declare i32 @atto_native_launch(i32, ptr, ptr, ptr, ptr, i64, i64)\n"
              "define i32 @main(i32 %argc, ptr %argv) {\n"
              "  %status = call i32 @atto_native_launch(i32 %argc, ptr %argv, ptr @pkg, ptr @symbol, ptr @digest, i64 "
           << a << ", i64 " << b << ")\n  ret i32 %status\n}\n";
        return ir.str();
    }
};

inline int run(int argc, char **argv) {
#if defined(__linux__) && !defined(ATTO_TENANT_ONLY)
    const bool session = argc == 7 && std::string_view(argv[1]) == "--native-session-v1";
    const bool buffer = argc == 8 && std::string_view(argv[7]) == "bytes->bytes";
    if ((!buffer && argc != 7) || (!session && std::string_view(argv[1]) != "--native-dep-v1") ||
        std::string_view(argv[2]) != "regular") {
        std::cerr << "E_NATIVE_DENIED\n";
        return 1;
    }
    try {
        constexpr std::size_t limit = 262144;
        const std::string_view file(argv[6]);
        struct stat info{};
        if (file.size() < 6 || file.substr(file.size()-5) != ".atto" ||
            ::lstat(argv[6], &info) || !S_ISREG(info.st_mode)) throw std::invalid_argument("input");
        const auto id = ores_source_identity(info);
        const auto source = read_regular_source(argv[6], limit, "limit", nullptr, &id);
        require_valid_source_utf8(source);
        const auto ir = Parser(source).emit(argv[3],argv[4],argv[5],session,buffer);
        std::cout << ir << std::flush;
        return std::cout ? 0 : 1;
    } catch (const std::exception&) {
        std::cerr << "E_NATIVE_SOURCE\n";
        return 1;
    }
#else
    (void)argc; (void)argv;
    std::cerr << "E_NATIVE_DENIED\n";
    return 1;
#endif
}
} // namespace oreslang::native_dep_v1
