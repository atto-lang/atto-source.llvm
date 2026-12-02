// Executable source-admission regression using the production header only.
// No LLVM or OresVM dependency; safe on supported POSIX host compilers.
#include "oreslang/frontend/SourceInput.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>

namespace fs = std::filesystem;
void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
template<class F> void rejects(F&& operation, const char* reason) {
    bool rejected = false;
    try { operation(); } catch (const std::runtime_error&) { rejected = true; }
    check(rejected, reason);
}
void rejects_source_at(std::string_view source, std::string_view expected) {
    try {
        require_valid_source_utf8(source);
    } catch (const std::runtime_error& failure) {
        check(std::string_view(failure.what()) == expected,
              "source rejection offset or category mismatched");
        return;
    }
    throw std::runtime_error("invalid source was admitted");
}

std::string observed_source_error(std::string_view input) {
    try { require_valid_source_utf8(input); }
    catch (const std::runtime_error& failure) { return failure.what(); }
    return {};
}

std::string model_one_byte(unsigned byte, unsigned offset) {
    const std::string suffix = " at byte offset " + std::to_string(offset);
    if (byte == 0) return "native source contains NUL byte" + suffix;
    if (byte == 27 || byte == 127) return "native source contains terminal control byte" + suffix;
    if (byte >= 128) return "native source is not valid UTF-8" + suffix;
    return {};
}

std::string model_two_bytes(unsigned first, unsigned second) {
    if (first < 128) {
        const auto error = model_one_byte(first, 0);
        return error.empty() ? model_one_byte(second, 1) : error;
    }
    if (first >= 194 && first <= 223) {
        if (second < 128 || second > 191) return "native source is not valid UTF-8 at byte offset 1";
        if (first == 216 && second == 156) return "source contains bidirectional Unicode control at byte offset 0";
        return {};
    }
    return "native source is not valid UTF-8 at byte offset 0";
}

// Exhaustively check the exact diagnostic, not merely acceptance, over the
// complete one- and two-byte input domain, including mixed-error precedence.
void check_two_byte_language() {
    for (unsigned a = 0; a < 256; ++a) {
        const char single[] = {static_cast<char>(a)};
        check(observed_source_error(std::string_view(single, 1)) == model_one_byte(a, 0),
              "one-byte source diagnostic mismatch");
        for (unsigned b = 0; b < 256; ++b) {
            const char input[] = {static_cast<char>(a), static_cast<char>(b)};
            check(observed_source_error(std::string_view(input, 2)) == model_two_bytes(a, b),
                  "two-byte source diagnostic mismatch");
        }
    }
}

// Independent encoder plus code-point policy: exhaust the Unicode code-point
// domain and verify the byte offset after both ASCII and multibyte prefixes.
std::string encode_code_point(unsigned cp) {
    std::string result;
    if (cp < 0x80) result.push_back(static_cast<char>(cp));
    else {
        const unsigned width = cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
        const unsigned lead = width == 2 ? 0xc0 : width == 3 ? 0xe0 : 0xf0;
        result.push_back(static_cast<char>(lead | (cp >> (6 * (width - 1)))));
        for (unsigned i = width - 1; i > 0; --i)
            result.push_back(static_cast<char>(0x80 | ((cp >> (6 * (i - 1))) & 0x3f)));
    }
    return result;
}

void check_unicode_code_point_domain() {
    const std::string prefix = "x" + encode_code_point(0x1f600);
    for (unsigned cp = 0; cp <= 0x10ffff; ++cp) {
        const auto encoded = encode_code_point(cp);
        std::string expected;
        if (cp == 0) expected = "native source contains NUL byte at byte offset 5";
        else if (cp == 27 || cp == 127)
            expected = "native source contains terminal control byte at byte offset 5";
        else if (cp >= 0xd800 && cp <= 0xdfff)
            expected = "native source is not valid UTF-8 at byte offset 6";
        else if (cp == 0x061c || cp == 0x200e || cp == 0x200f ||
                 (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069))
            expected = "source contains bidirectional Unicode control at byte offset 5";
        check(observed_source_error(prefix + encoded) == expected,
              "Unicode code-point admission or byte offset mismatch");
    }
}

int main() {
    try {
        const fs::path dir = fs::temp_directory_path() /
            ("ores-source-input-admission-" + std::to_string(::getpid()) + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directory(dir);
        struct Cleanup {
            fs::path path;
            ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); }
        } cleanup{dir};
        const auto source = dir / "main.ores";
        { std::ofstream output(source, std::ios::binary); output << "abcdef"; }
        const auto name = source.string();
        SourceIdentity original;
        check(read_regular_source(name.c_str(), 6, "source too large", &original) == "abcdef",
              "regular source did not load");
        check(original.valid, "regular source omitted inode identity");
        rejects([&] { (void)read_regular_source(name.c_str(), 5, "source too large"); },
                "source budget not enforced");
        const auto bound = dir / "identity-bound.ores";
        { std::ofstream output(bound, std::ios::binary); output << "approved"; }
        const auto bound_name = bound.string();
        const auto approved_identity =
            capture_source_identity(bound_name.c_str(), 64, "source too large");
        SourceIdentity bound_identity;
        check(read_regular_source(
                  bound_name.c_str(), 64, "source too large",
                  &bound_identity, &approved_identity) == "approved",
              "unchanged expected source identity rejected");
        check(ores_source_identity_equal(approved_identity, bound_identity),
              "expected source identity changed on stable read");

        const auto replacement = dir / "identity-replacement.ores";
        { std::ofstream output(replacement, std::ios::binary); output << "replacement"; }
        fs::rename(replacement, bound);
        rejects([&] {
            (void)read_regular_source(
                bound_name.c_str(), 64, "source too large",
                nullptr, &approved_identity);
        }, "same-path regular-file replacement escaped expected identity");

        const auto alias = dir / "regular-link.ores";
        fs::create_symlink("main.ores", alias);
        const auto alias_expected =
            capture_source_identity(alias.c_str(), 6, "source too large");
        SourceIdentity alias_id;
        check(read_regular_source(
                  alias.c_str(), 6, "source too large",
                  &alias_id, &alias_expected) == "abcdef",
              "regular file symlink rejected");
        check(alias_id.valid && alias_id.device == original.device &&
              alias_id.inode == original.inode, "symlink changed source identity");
        const auto hard = dir / "hard-link.ores";
        fs::create_hard_link(source, hard);
        SourceIdentity hard_id;
        check(read_regular_source(hard.c_str(), 6, "source too large", &hard_id) == "abcdef",
              "hard-linked source rejected");
        check(hard_id.valid && hard_id.inode == original.inode &&
              hard_id.device == original.device, "hard link lost inode identity");
        const auto fifo = dir / "nonregular.ores";
        check(::mkfifo(fifo.c_str(), 0600) == 0, "cannot create FIFO fixture");
        rejects([&] { (void)read_regular_source(fifo.c_str(), 10, "source too large"); },
                "FIFO was admitted or blocked");
        rejects([&] { (void)read_regular_source("/dev/null", 10, "source too large"); },
                "character device was admitted");
        struct stat before{};
        check(::stat(source.c_str(), &before) == 0, "stat fixture failed");
        check(ores_source_stat_stable(before, before), "stable stat rejected");
        auto altered = before;
        ++altered.st_size;
        check(!ores_source_stat_stable(before, altered), "size change accepted");
        altered = before; ++altered.st_ino;
        check(!ores_source_stat_stable(before, altered), "inode change accepted");
#if defined(__APPLE__)
        altered = before; ++altered.st_mtimespec.tv_nsec;
#else
        altered = before; ++altered.st_mtim.tv_nsec;
#endif
        check(!ores_source_stat_stable(before, altered), "mtime change accepted");
        require_valid_source_utf8("valid ASCII");
        rejects_source_at(std::string("\0", 1),
                          "native source contains NUL byte at byte offset 0");
        rejects_source_at(std::string("ab\0cd", 5),
                          "native source contains NUL byte at byte offset 2");
        rejects_source_at(std::string("a\x80", 2),
                          "native source is not valid UTF-8 at byte offset 1");
        rejects_source_at(std::string("x\xe2\x28\xa1", 4),
                          "native source is not valid UTF-8 at byte offset 2");
        rejects_source_at(std::string("ok\xe2\x82", 4),
                          "native source is not valid UTF-8 at byte offset 2");
        rejects_source_at(std::string("\xed\xa0\x80", 3),
                          "native source is not valid UTF-8 at byte offset 1");
        rejects_source_at(std::string("x\r\n\x1b", 4),
                          "native source contains terminal control byte at byte offset 3");
        rejects_source_at(std::string("/* caf\xc3\xa9 */\x7f", 12),
                          "native source contains terminal control byte at byte offset 11");
        rejects_source_at(std::string("\x1b\0", 2),
                          "native source contains terminal control byte at byte offset 0");
        rejects_source_at(std::string("\0\x7f", 2),
                          "native source contains NUL byte at byte offset 0");
        rejects_source_at(std::string("x\xe2\x80\xae", 4),
                          "source contains bidirectional Unicode control at byte offset 1");
        rejects_source_at(std::string("x\xd8\x9c", 3),
                          "source contains bidirectional Unicode control at byte offset 1");
        require_valid_source_utf8(std::string("\xf4\x8f\xbf\xbf", 4));
        require_valid_source_utf8(std::string("e\xcc\x81", 3));
        require_valid_source_utf8("\"\\u001b\"");
        rejects_source_at(std::string("\"a\0\"", 4),
                          "native source contains NUL byte at byte offset 2");
        rejects_source_at(std::string("/* caf\xc3\xa9 */\0", 12),
                          "native source contains NUL byte at byte offset 11");
        rejects_source_at(std::string("\xe0\x80\x80", 3),
                          "native source is not valid UTF-8 at byte offset 1");
        rejects_source_at(std::string("x\xf0\x90\x80", 4),
                          "native source is not valid UTF-8 at byte offset 1");
        rejects_source_at(std::string("\xc0\xaf", 2),
                          "native source is not valid UTF-8 at byte offset 0");
        rejects_source_at(std::string("\xf4\x90\x80\x80", 4),
                          "native source is not valid UTF-8 at byte offset 1");
        rejects_source_at(std::string("/* \x1b */", 7),
                          "native source contains terminal control byte at byte offset 3");
        rejects_source_at(std::string("// \x7f\n", 5),
                          "native source contains terminal control byte at byte offset 3");
        check_two_byte_language();
        check_unicode_code_point_domain();
        rejects([&] { require_valid_source_utf8(std::string("\xC0\xAF", 2)); },
                "overlong UTF-8 admitted");
        rejects([&] { require_valid_source_utf8(std::string("ab\0cd", 5)); },
                "binary NUL admitted");
        rejects([&] { require_valid_source_utf8(std::string("/*\x1b*/", 5)); },
                "ESC inside comment was admitted");
        rejects([&] { require_valid_source_utf8(std::string("\"\x7f\"", 3)); },
                "DEL inside literal was admitted");
        require_valid_source_utf8("\t\r\nordinary ASCII");
        // A regular-file size check must apply to both the exact buffer edge
        // and growth past that edge, not merely small fixture files.
        const auto large = dir / "buffer-boundary.ores";
        const std::string block(8192, 'a');
        { std::ofstream output(large, std::ios::binary); output.write(block.data(), block.size()); }
        check(read_regular_source(large.c_str(), 8192, "source too large").size() == 8192,
              "8 KiB exact boundary rejected");
        rejects([&] { (void)read_regular_source(large.c_str(), 8191, "source too large"); },
                "8 KiB over-budget source admitted");
        { std::ofstream output(large, std::ios::binary); output << block << 'b'; }
        check(read_regular_source(large.c_str(), 8193, "source too large").size() == 8193,
              "8 KiB plus one byte rejected");
        rejects([&] { (void)read_regular_source(large.c_str(), 8192, "source too large"); },
                "growth past 8 KiB limit admitted");
        { std::ofstream output(large, std::ios::binary); }
        check(read_regular_source(large.c_str(), 0, "source too large").empty(),
              "empty regular source rejected at zero-byte limit");
        rejects([&] { (void)read_regular_source(dir.c_str(), 8192, "source too large"); },
                "directory admitted as source");
        rejects([&] { (void)read_regular_source((dir / "not-found.ores").c_str(),
                                             8192, "source too large"); },
                "nonexistent source admitted");
        const std::string malformed[] = {
            std::string("\x80", 1), std::string("\xC1\xBF", 2),
            std::string("\xE0\x80\x80", 3), std::string("\xED\xA0\x80", 3),
            std::string("\xF4\x90\x80\x80", 4), std::string("\xF5\x80\x80\x80", 4),
            std::string("\xF0\x90", 2),
        };
        for (const auto& input : malformed)
            rejects([&] { require_valid_source_utf8(input); }, "malformed Unicode admitted");
        require_valid_source_utf8(std::string("\xE4\xB8\xAD", 3)); // CJK
        require_valid_source_utf8(std::string("\xF0\x9F\x98\x80", 4)); // emoji
        std::cout << "PASS native source admission: regular/links, FIFO, 8 KiB bounds, snapshot metadata, UTF-8\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL native source admission: " << error.what() << '\n';
        return 1;
    }
}
