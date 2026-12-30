#include "oreslang/DirectPair.hpp"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SHA256.h"
#include "oreslang/frontend/CallableSelector.hpp"
#include "oreslang/frontend/ChannelGuestGate.hpp"
#include "oreslang/runtime/SourceContinuation.h"
#include "oreslang/runtime/SourceActorBootstrap.h"
#include "oreslang/frontend/Parser.hpp"
#include "pipe_template_segments_v1.hpp"
#include "oreslang/frontend/NamedRecursiveScalarSource.hpp"
#include "oreslang/frontend/SourceInput.hpp"
#include "oreslang/frontend/PortableUnicodeIdentifier.hpp"
#include "oreslang/frontend/QuantityUnit.hpp"
#include "oreslang/frontend/VerifiedI64Range.hpp"
#include "oreslang/frontend/VerifiedProtocol.hpp"
#include "oreslang/types/CoreTypeRegistry.hpp"
#include "oreslang/frontend/PointerIntSyntax.hpp"
#include "oreslang/frontend/NativeTelemetryLiteralV1.hpp"
#include "oreslang/types/NativeClassLayout.hpp"
#include "oreslang/types/OwnershipChecker.hpp"
#include "oreslang/frontend/GpuLaunchSourceMir.hpp"
#include "oreslang/frontend/GpuKernelSourceLink.hpp"
#include "oreslang/frontend/GpuKernelBodyHir.hpp"
#include "oreslang/frontend/GpuKernelOpenClSource.hpp"
#include "oreslang/frontend/MethodResolver.hpp"
#include "oreslang/types/NativeScalarTypes.hpp"
#include "oreslang/types/InvertedProductionSourceMir.hpp"
#include "oreslang/types/NativeSumTypes.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <memory>
#include <cstring>
#include <cstdio>
#include <optional>
#include <functional>
#include <cctype>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace oreslang {
namespace {

enum class Kind { Identifier, Integer, String, Template, PipeString, Symbol, End };
struct Token {
    Kind kind;
    std::string_view text;
    std::size_t offset;
};

bool exceptional_control(std::string_view word) {
    return word == "throw" || word == "raise" || word == "panic" ||
           word == "recover" || word == "defer" || word == "try" ||
           word == "catch" || word == "finally" || word == "trap" || word == "trap!";
}

bool digit(char ch) { return ch >= '0' && ch <= '9'; }
bool identifier_part_at(std::string_view text, std::size_t offset) {
    const auto scalar = frontend::unicode_at(text, offset);
    return scalar.width != 0 && frontend::portable_name_part(scalar.value);
}
bool identifier_before(std::string_view text, std::size_t offset) {
    if (!offset) return false;
    auto start = offset - 1;
    while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xc0u) == 0x80u) --start;
    const auto scalar = frontend::unicode_at(text, start);
    return scalar.width && start + scalar.width == offset &&
           frontend::portable_name_part(scalar.value);
}

inline constexpr std::size_t kMaxNativeBlockCommentNesting = 128;
inline constexpr std::size_t kMaxNativeTemplateInterpolations = 1024;

bool reserved_unsafe_stdlib_import(std::string_view path) {
    // G0: lexical package identity is compared before loading native modules.
    // Later path normalization must not make std/./unsafe look harmless.
    const auto reserved = [](std::string_view candidate) {
        // Exact components avoid both alias laundering and substring matches.
        std::vector<std::string_view> parts;
        for (std::size_t from = 0; from < candidate.size();) {
            const auto end = candidate.find_first_of("/.:", from);
            const auto part = candidate.substr(from, end == std::string_view::npos
                ? candidate.size() - from : end - from);
            if (!part.empty()) parts.push_back(part);
            if (end == std::string_view::npos) break;
            from = end + 1;
        }
        const std::size_t offset = !parts.empty() &&
            (parts[0] == "atto" || parts[0] == "ores") ? 1 : 0;
        return parts.size() > offset + 1 &&
               parts[offset] == "std" && parts[offset + 1] == "unsafe";
    };
    if (reserved(path)) return true;
    // Track the first three logical segments before traversal erases them.
    // This is linear in path size and does not repeatedly join prefixes.
    std::vector<std::string_view> prefix;
    std::vector<std::size_t> stack;
    std::size_t root_depth = 0;
    for (std::size_t from = 0; from <= path.size();) {
        const auto slash = path.find('/', from);
        const auto component = path.substr(from, slash == std::string_view::npos
            ? path.size() - from : slash - from);
        if (component == "..") {
            if (root_depth != 0 && stack.size() <= root_depth) return true;
            if (!stack.empty()) {
                prefix.resize(stack.back());
                stack.pop_back();
            }
        } else if (!component.empty() && component != ".") {
            stack.push_back(prefix.size());
            for (std::size_t at = 0; at < component.size() && prefix.size() < 3;) {
                const auto delimiter = component.find_first_of(".:", at);
                const auto segment = component.substr(at, delimiter == std::string_view::npos
                    ? component.size() - at : delimiter - at);
                if (!segment.empty()) prefix.push_back(segment);
                if (delimiter == std::string_view::npos) break;
                at = delimiter + 1;
            }
            const std::size_t offset = !prefix.empty() &&
                (prefix[0] == "atto" || prefix[0] == "ores") ? 1 : 0;
            if (prefix.size() > offset && prefix[offset] == "std") {
                if (root_depth == 0) root_depth = stack.size();
                if (prefix.size() > offset + 1 && prefix[offset + 1] == "unsafe") return true;
            }
        }
        if (slash == std::string_view::npos) break;
        from = slash + 1;
    }
    return false;
}

[[noreturn]] void template_error(std::string_view detail, std::size_t offset) {
    throw std::runtime_error("native template " + std::string(detail) +
                             " at byte " + std::to_string(offset));
}

// Both modes use the same bounded lexical boundary scanner. Preserve the
// legacy error categories in addition to the stable pipe-template codes.
[[noreturn]] void translate_template_boundary_error(const std::runtime_error& error,
                                                    std::size_t origin) {
    const std::string_view detail(error.what());
    if (detail.find("DEPTH_LIMIT") != std::string_view::npos)
        template_error("interpolation nesting limit exceeded (32)", origin);
    if (detail.find("BRACE_LIMIT") != std::string_view::npos)
        template_error("interpolation brace nesting limit exceeded (256)", origin);
    if (detail.find("COMMENT_LIMIT") != std::string_view::npos)
        template_error("block comment nesting limit exceeded (128)", origin);
    if (detail.find("HOLE_LIMIT") != std::string_view::npos)
        template_error("interpolation count limit exceeded (1024)", origin);
    if (detail.find("HOLE_UNTERMINATED") != std::string_view::npos)
        template_error("has unterminated interpolation", origin);
    if (detail.find("COMMENT") != std::string_view::npos)
        template_error("has unterminated block comment", origin);
    if (detail.find("QUOTE") != std::string_view::npos)
        template_error("has unterminated quoted string or template escape", origin);
    throw error;
}

std::size_t template_interpolation_close(std::string_view source, std::size_t from,
                                         std::size_t nesting, std::size_t origin) {
    atto::pipe_template_v1::Budget budget;
    try {
        return atto::pipe_template_v1::hole_end(source, from, nesting, budget, false);
    } catch (const std::runtime_error& error) {
        translate_template_boundary_error(error, origin);
    }
}

std::size_t template_close(std::string_view source, std::size_t from,
                           std::size_t nesting, std::size_t origin) {
    atto::pipe_template_v1::Budget budget;
    try {
        return atto::pipe_template_v1::backtick_end(source, from, nesting, budget, false);
    } catch (const std::runtime_error& error) {
        translate_template_boundary_error(error, origin);
    }
}

bool reserved(std::string_view name) {
    // Keep these reserved even while their grammar is unsupported.
    // Contextual words (borrow, critical, enum, gen, pure, requires, serial,
    // structural, suspend, using) are ordinary identifiers, as in the Java
    // lexer (KeywordTaxonomyLexerExecutionTest) and the spec ch.23 taxonomy;
    // the parser recognizes them only at their declaration/modifier sites.
    static constexpr std::string_view words[] = {
        "define", "class", "pattern", "module", "contract", "conforms", "namespace",
        "import", "export", "from", "as", "extends", "implements", "try", "catch",
        "throw", "raise", "panic", "recover", "unsafe",
        "finally", "end", "fi", "if", "ifnot", "unless", "guard", "do", "else", "then", "new",
        "spawn", "stop", "done", "await", "rt", "async", "suspends", "generator",
        "nlex", "trap", "actor", "isoactor", "def", "fnc", "routine",
        "while", "for", "of", "loop", "block", "break", "continue", "yield",
        "super", "elseif", "elif", "switch", "match", "matches", "is",
        "default", "eq", "neq", "And", "Or", "Xor", "nb", "select", "readch", "writech",
        "cb", "shared", "untrusted", "type", "types", "typeof",
        "interface", "trait", "struct", "impl", "abstract", "void", "Iterator", "AsyncIterator",
        "static", "pub", "private", "return", "defer", "throw", "raise",
        "panic", "recover", "val", "const",
        "let", "mut", "self", "true", "false", "null", "obj", "arr",
        "gpu", "cpu", "quantum", "over", "int", "bool",
        "Some", "None", "Ok", "Err", "critical-read", "critical-write", "nb-select"
    };
    return std::find(std::begin(words), std::end(words), name) != std::end(words);
}

enum class ChannelLexing { Reject, Probe, ClosedTask };

struct LexicalDiagnostic final : std::runtime_error {
    const char* code;
    std::size_t start_byte, end_byte;
    LexicalDiagnostic(const char* id, std::size_t begin, std::size_t end, const char* detail)
        : std::runtime_error(std::string(id) + ": " + detail + " at byte " + std::to_string(begin)),
          code(id), start_byte(begin), end_byte(end) {}
};

class Lexer {
public:
    explicit Lexer(std::string_view source, std::size_t unsafe_base_offset = 0,
                   bool allow_pointer_int = false,
                   ChannelLexing channel_lexing = ChannelLexing::Reject)
        : source_(source), unsafe_base_offset_(unsafe_base_offset),
          allow_pointer_int_(allow_pointer_int), channel_lexing_(channel_lexing) {}

private:
    void skip_trivia() {
        for (;;) {
            if (at_ == source_.size()) return;
            const unsigned char ch = static_cast<unsigned char>(source_[at_]);
            if (std::isspace(ch)) { ++at_; continue; }
            if (source_.substr(at_, 2) == "//") {
                // Both CR and LF end comments; match template interpolation scanning.
                // A CR-only source file must not hide the next line's
                // reserved unsafe token inside a line comment.
                const auto end = source_.find_first_of("\r\n", at_ + 2);
                at_ = end == std::string_view::npos ? source_.size() : end;
                continue;
            }
            if (source_.substr(at_, 2) == "/*") {
                const auto start = at_;
                at_ += 2;
                std::size_t depth = 1;
                while (depth != 0) {
                    if (at_ == source_.size()) {
                        throw std::runtime_error("unterminated block comment at byte "
                                                 + std::to_string(start));
                    }
                    if (source_.substr(at_, 2) == "/*") {
                        if (depth >= kMaxNativeBlockCommentNesting)
                            throw std::runtime_error("block comment nesting exceeds 128 at byte "
                                                     + std::to_string(start));
                        at_ += 2;
                        ++depth;
                    }
                    else if (source_.substr(at_, 2) == "*/") { at_ += 2; --depth; }
                    else ++at_;
                }
                continue;
            }
            break;
        }
    }
public:
    Token next() {
        skip_trivia();
        if (at_ == source_.size()) return {Kind::End, {}, at_};
        const std::size_t start = at_;
        const char ch = source_[at_];
        if (channel_lexing_ == ChannelLexing::ClosedTask &&
                (ch == '"' || ch == '\'' || static_cast<unsigned char>(ch) == 0x60))
            throw std::runtime_error("native scalar continuation forbids quoted or template tokens");
        if (ch == '@' && atto::pipe_template_v1::has_opener(source_, at_)) {
            if (channel_lexing_ == ChannelLexing::ClosedTask)
                throw std::runtime_error("native scalar continuation forbids quoted or template tokens");
            atto::pipe_template_v1::Budget budget;
            at_ = atto::pipe_template_v1::scan_segments(source_, at_, 0, budget, false).end;
            // Keep the complete source spelling opaque in the token stream.
            return {Kind::PipeString, source_.substr(start, at_ - start), start};
        }
        // Exact non-letter UTF-8 aliases share the existing suspension
        // effect and native admission gates. Never rewrite source trivia.
        if (source_.substr(at_, 3) == "\xE2\xA7\x96" ||
                source_.substr(at_, 3) == "\xE2\x88\x82") {
            at_ += 3;
            return {Kind::Identifier, "suspends", start};
        }
        // U+2022 is a callable-header separator, never an ownership arrow.
        if (source_.substr(at_, 3) == "\xE2\x80\xA2") {
            at_ += 3;
            return {Kind::Symbol, source_.substr(start, 3), start};
        }
        const auto scalar = frontend::unicode_at(source_, at_);
        if (scalar.width && frontend::portable_name_start(scalar.value)) {
            at_ += scalar.width;
            while (identifier_part_at(source_, at_)) at_ += frontend::unicode_at(source_, at_).width;
            // Keep 'critical-read' / 'critical-write' as ordinary
            // IDENT '-' IDENT tokens. The parser recognizes them *only*
            // in callable modifier positions: arbitrary expressions must
            // never lose subtraction because of declaration syntax.
            // Existing nb-select recognition is intentionally unchanged
            // until native select lowering supports that grammar.
            const auto first = source_.substr(start, at_ - start);
            if (first == "rt") {
                auto lookahead = *this;
                lookahead.skip_trivia();
                const auto next = lookahead.at_;
                if (source_.substr(next, 4) == "fail" &&
                        !identifier_part_at(source_, next + 4))
                    throw LexicalDiagnostic("E_REMOVED_RT_FAIL", start, next + 4,
                                            "use typed throw! or raise!");
            }
            if (first == "return" && at_ < source_.size() && source_[at_] == '?') {
                ++at_;
                if (at_ < source_.size() && source_[at_] == '=') ++at_;
                return {Kind::Symbol, source_.substr(start, at_ - start), start};
            }
            // Transfer aliases require the same complete-bang ASCII separator
            // as the Rust frontend. Comparisons and bare identifiers are inert.
            const bool effect_bang = first == "throw" || first == "raise" || first == "panic";
            if ((effect_bang || first == "take" || first == "move" || first == "mut") &&
                    at_ < source_.size() && source_[at_] == '!' &&
                    source_.substr(at_, 2) != "!=" &&
                    !(source_.substr(at_, 3) == "!eq" &&
                      (at_ + 3 == source_.size() || !identifier_part_at(source_, at_ + 3)))) {
                const auto after = at_ + 1;
                if (after == source_.size() ||
                        std::string_view(" \t\r\n\v\f").find(source_[after]) == std::string_view::npos)
                    throw LexicalDiagnostic("E_BANG_KEYWORD_WHITESPACE", start, after,
                        effect_bang ? "whitespace required after bang keyword" :
                                      "whitespace required after complete ownership bang");
            }
            // Normalize only the attached, validated single-bang qualifier.
            // Keep its source offset and consume the bang, but return the
            // existing mut spelling so no new ownership operation is created.
            if (first == "mut" && at_ < source_.size() && source_[at_] == '!' &&
                    source_.substr(at_, 2) != "!=" &&
                    !(source_.substr(at_, 3) == "!eq" &&
                      (at_ + 3 == source_.size() || !identifier_part_at(source_, at_ + 3)))) {
                ++at_;
                return {Kind::Identifier, first, start};
            }
            if (first == "susp")
                return {Kind::Identifier, "suspends", start};
            // Channel<int> has a distinct result/EOF/cancellation/ownership
            // representation. Reject the exact nominal type before any
            // scalar i64 LLVM lowering can reinterpret it as integers or
            // accidentally make a typed receive/send appear supported.
            // This is the canonical tokenizing path: quoted literals and
            // comments cannot manufacture this check.
            if (channel_lexing_ == ChannelLexing::Reject && first == "Channel" &&
                    frontend::looks_like_channel_int(source_, at_)) {
                throw std::runtime_error(
                    "CHANNEL_GUEST_UNSUPPORTED: native LLVM requires checked "
                    "Channel<int> Result<Option<int>,IoError> transport, "
                    "nonparking suspension, bounded writes and ownership "
                    "before guest IR (at byte " + std::to_string(start) + ")");
            }
            // Pointer is a compiler-known nominal builtin, not a user class
            // or scalar name. Do not erase <T>, silently treat it as i64, or
            // emit LLVM before region/provenance and drop checks exist.
            // Lexing keeps quoted strings and comments opaque, so this
            // cannot reject a harmless occurrence in documentation or data.
            if (first == "Pointer" && !allow_pointer_int_) {
                throw std::runtime_error(
                    "native Pointer<T> full-AOT lowering unsupported: requires "
                    "typed region/generation provenance, bounds, ownership and "
                    "deterministic cleanup before LLVM IR (at byte " +
                    std::to_string(start) + ")");
            }
            // G0: do not parse an unsupported unsafe operation as a normal
            // identifier, callable or arithmetic expression. Templates are
            // lexed recursively only for their interpolated expressions.
            if (first == "unsafe") {
                throw std::runtime_error(
                    "unsafe is reserved until checked unsafe effects and backend "
                    "lowering exist at byte " +
                    std::to_string(unsafe_base_offset_ + start));
            }
            if (first == "nb" && source_.substr(at_, 7) == "-select") {
                const auto end = at_ + 7;
                if (end == source_.size() ||
                        (source_[end] != '-' && !identifier_part_at(source_, end))) {
                    at_ = end;
                }
            }
            // Treat contiguous trap! as the same checked Result operator as trap.
            // Do not consume the inequality operators != or !eq.
            if (first == "trap" && at_ < source_.size() && source_[at_] == '!'
                    && source_.substr(at_, 2) != "!="
                    && !(source_.substr(at_, 3) == "!eq"
                         && (at_ + 3 == source_.size() || !identifier_part_at(source_, at_ + 3)))) {
                ++at_;
            }
            return {Kind::Identifier, source_.substr(start, at_ - start), start};
        }
        if (scalar.width && scalar.value == 0xacu) {
            at_ += scalar.width;
            return {Kind::Symbol, source_.substr(start, scalar.width), start};
        }
        if (ch == '"' || ch == '\'') {
            const char quote = ch;
            ++at_;
            const auto content = at_;
            while (at_ < source_.size() && source_[at_] != quote) {
                if (source_[at_] == '\\') {
                    ++at_;
                    if (at_ == source_.size()) break;
                }
                ++at_;
            }
            if (at_ == source_.size()) throw std::runtime_error("unterminated native string at byte " + std::to_string(start));
            const auto text = source_.substr(content, at_ - content);
            ++at_;
            return {Kind::String, text, start};
        }
        if (static_cast<unsigned char>(ch) == 0x60) {
            const auto close = template_close(source_, at_ + 1, 0, start);
            const auto text = source_.substr(at_ + 1, close - at_ - 1);
            at_ = close + 1;
            return {Kind::Template, text, start};
        }
        if (digit(ch)) {
            ++at_;
            while (at_ < source_.size() && (digit(source_[at_]) || source_[at_] == '_')) {
                ++at_;
            }
            // Match Java/Graal's real-literal boundaries before returning an
            // integer token. Native LLVM is intentionally i64-only today:
            // splitting 1.25 into 1 '.' 25, or 1e4 into 1 'e4', can
            // misdiagnose or accidentally compile a different program.
            bool real = false;
            if (at_ + 1 < source_.size() && source_[at_] == '.' &&
                    digit(source_[at_ + 1])) {
                real = true;
                at_ += 2;
                while (at_ < source_.size() &&
                        (digit(source_[at_]) || source_[at_] == '_')) ++at_;
            }
            if (at_ < source_.size() && (source_[at_] == 'e' || source_[at_] == 'E')) {
                const std::size_t exponent = at_;
                ++at_;
                if (at_ < source_.size() &&
                        (source_[at_] == '+' || source_[at_] == '-')) ++at_;
                if (at_ < source_.size() && digit(source_[at_])) {
                    real = true;
                    ++at_;
                    while (at_ < source_.size() &&
                            (digit(source_[at_]) || source_[at_] == '_')) ++at_;
                } else {
                    at_ = exponent; // Let existing parser diagnose malformed syntax.
                }
            }
            if (at_ < source_.size() && source_[at_] == 'd' &&
                    (at_ + 1 == source_.size() || !identifier_part_at(source_, at_ + 1))) {
                ++at_;
                real = true;
            }
            if (real) {
                throw std::runtime_error(
                        "native floating-point/decimal literal unsupported until typed "
                        "LLVM f32/f64 and exact decimal lowering (at byte " +
                        std::to_string(start) + ")");
            }
            return {Kind::Integer, source_.substr(start, at_ - start), start};
        }
        // Canonical return-type arrows are a single token. A spaced "- >"
        // must not accidentally become a valid declaration separator.
        if (source_.substr(at_, 2) == "->") {
            at_ += 2;
            return {Kind::Symbol, source_.substr(start, 2), start};
        }
        // Contiguous '==' is one token, matching the Java/Graal lexer.
        if (source_.substr(at_, 2) == "==") {
            at_ += 2;
            return {Kind::Symbol, source_.substr(start, 2), start};
        }
        // Atomic !eq alias, never consume a prefix of an identifier.
        // Preserve the spelling; the equality parser recognizes it directly.
        if (source_.substr(at_, 3) == "!eq" &&
                (at_ + 3 == source_.size() ||
                 !identifier_part_at(source_, at_ + 3))) {
            at_ += 3;
            return {Kind::Symbol, source_.substr(start, 3), start};
        }
        // Return-first bullet is an indivisible UTF-8 source declaration
        // marker. Ordinary '<' and '-' stay separate for expressions.
        if (source_.substr(at_, 3) == "\xE2\x80\xA2") {
            at_ += 3;
            return {Kind::Symbol, source_.substr(start, 3), start};
        }
        // Longest contiguous caret token first; do not accept spaced ^^ =.
        if (source_.substr(at_, 3) == "^^=") {
            at_ += 3;
            return {Kind::Symbol, source_.substr(start, 3), start};
        }
        if (source_.substr(at_, 3) == "^?=" || source_.substr(at_, 2) == "^?") {
            at_ += source_.substr(at_, 3) == "^?=" ? 3 : 2;
            return {Kind::Symbol, source_.substr(start, at_ - start), start};
        }
        // Contiguous comparison/logical operators are single tokens, matching
        // the Java/Graal precedence grammar.
        for (std::string_view op : {"->", "::", "|>", "<|", "==", "!=", "<=", ">=", "&&", "||", "^^", ".(", ".{"}) {
            if (source_.substr(at_, 2) == op) {
                at_ += 2;
                return {Kind::Symbol, source_.substr(start, 2), start};
            }
        }
        // Only the bounded unary tuple-pattern parser consumes a bare bar.
        // Ordinary closures remain explicitly unsupported.
        if (ch == '|') {
            ++at_;
            return {Kind::Symbol, source_.substr(start, 1), start};
        }
        // Injected mutable state changes ownership and runtime lifetime.
        // No native annotation HIR exists yet: reject before '@' can be
        // treated as a generic symbol or discarded during source lowering.
        // This lexer only reaches executable tokens (not comments/strings).
        if (ch == '@') {
            std::size_t after_name = start + 1;
            while (identifier_part_at(source_, after_name))
                after_name += frontend::unicode_at(source_, after_name).width;
            const auto annotation = source_.substr(start + 1, after_name - start - 1);
            if (annotation == "Inject" || annotation == "StateBacked" ||
                    annotation == "MutableStateContainer" || annotation == "StateContainer") {
                throw std::runtime_error(
                    "STATE_INJECTION_UNSUPPORTED: @" + std::string(annotation) +
                    " requires native typed region and borrow lowering at byte " +
                    std::to_string(start));
            }
        }
        if (ch == '@' && source_.substr(start, 15) == "@DefaultArgVals") {
            throw std::runtime_error("native @DefaultArgVals declaration requires "
                                     "checked named defaults, ownership and ABI lowering at byte "
                                     + std::to_string(start));
        }
        // The `~map(...)` / `~record(...)` / `~(...)` aggregate
        // proposals require typed product/Map layout, lifetime and
        // transactional admission. Reject them before accidental scalar
        // codegen or pseudo-object fallback. Ordinary unary '~' is likewise
        // unavailable in this restricted native scalar frontend.
        if (ch == '~') {
            // Only a tilde directly following the source keyword
            // 'structural' is lexically admitted. Every other tilde spelling
            // retains the original lexical fail-closed gate (including Map
            // constructors, unary '~', and bare record patterns).
            constexpr std::string_view marker = "structural";
            std::size_t before = start;
            while (before > 0 &&
                    std::isspace(static_cast<unsigned char>(source_[before - 1])))
                --before;
            if (before >= marker.size() &&
                    source_.substr(before - marker.size(), marker.size()) == marker &&
                    (before == marker.size() ||
                     !identifier_before(source_, before - marker.size()))) {
                ++at_;
                return {Kind::Symbol, source_.substr(start, 1), start};
            }
            throw std::runtime_error(
                "native tilde map/record literal unsupported until typed aggregate "
                "and ownership lowering at byte " + std::to_string(start));
        }
        // Admit '@' as a TOKEN only so existing parameter-local @Default guards
        // can issue their specific fail-closed diagnostic instead of a generic
        // unsupported-token error. No annotation execution is enabled.
        // '[' / ']' are plain tokens: only the GPU launch geometry and the
        // GPU kernel body envelope consume them; anywhere else the parser
        // rejects them before IR exactly like any other unexpected symbol.
        // '^' is the caret return marker. Bare '&' is admitted only as
        // typed infix integer AND; unary address-of remains unsupported.
        // Single pipe is a token for explicit unsupported actor union diagnostics.
        // This does not admit union lowering; typed scalar OR is parsed below. Longest-match
        // pipeline and Boolean operators have already been handled above.
        if (std::string_view("(){}[],:;+-*/%=.<>@?!^|&").find(ch) != std::string_view::npos) {
            ++at_;
            return {Kind::Symbol, source_.substr(start, 1), start};
        }
        if (ch == '^')
            throw std::runtime_error("'^' is reserved and is not AttoLang source syntax; use Integer.bitXor(a, b) at byte "
                                     + std::to_string(start));
        throw std::runtime_error("unsupported Oreslang token at byte "
                                 + std::to_string(start));
    }

private:
    std::string_view source_;
    // Only unsafe G0 lexical diagnostics need the absolute interpolation offset.
    // All normal token/AST offsets remain relative to the parsed source slice.
    std::size_t unsafe_base_offset_ = 0;
    std::size_t at_ = 0;
    bool allow_pointer_int_ = false; // only the exact opt-in closed-world profile
    ChannelLexing channel_lexing_;
};

std::unique_ptr<Expression> make_expression(Expression::Kind kind,
                                             std::size_t offset) {
    auto result = std::make_unique<Expression>();
    result->kind = kind;
    result->offset = offset;
    return result;
}

// Source nesting (parser recursion and non-pipeline AST edges) stays at 64.
// Java-compatible value pipelines add one AST level per stage without any
// parser recursion; java main admits 128 stages ("pipeline exceeds 128
// stages"). Pipeline edges therefore have their own budget, and recursive
// semantic/codegen walks are bounded by the sum of both budgets.
inline constexpr std::size_t kMaxNativeExpressionDepth = 64;
inline constexpr std::size_t kMaxNativePipelineStages = 128;
inline constexpr std::size_t kMaxNativeExpressionTreeDepth =
        kMaxNativeExpressionDepth + kMaxNativePipelineStages;

// Two-counter budget: `nesting` counts nodes reached through ordinary edges
// (the root counts as 1), `piped` counts edges from a |> stage call to its
// piped first argument along the current path. Recursion is bounded by
// nesting + piped <= kMaxNativeExpressionTreeDepth.
inline void require_expression_budget(const Expression& expr,
                                      std::size_t nesting,
                                      std::size_t piped) {
    if (nesting > kMaxNativeExpressionDepth) {
        throw std::runtime_error(
            "native expression nesting limit exceeded (64) at byte " +
            std::to_string(expr.offset));
    }
    if (piped > kMaxNativePipelineStages) {
        throw std::runtime_error(
            "nested pipelines exceed 128 stages along one native expression "
            "path at byte " + std::to_string(expr.offset));
    }
    auto ordinary = [&](const std::unique_ptr<Expression>& child) {
        if (child) require_expression_budget(*child, nesting + 1, piped);
    };
    ordinary(expr.left);
    ordinary(expr.right);
    ordinary(expr.condition);
    ordinary(expr.condition_lhs);
    ordinary(expr.condition_rhs);
    ordinary(expr.when_true);
    ordinary(expr.when_false);
    for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
        if (!expr.arguments[i]) continue;
        if (i == 0 && expr.pipeline_stage)
            require_expression_budget(*expr.arguments[i], nesting, piped + 1);
        else
            require_expression_budget(*expr.arguments[i], nesting + 1, piped);
    }
}

// Every recursive walk calls this at each node. Entering a walk (depth 1)
// checks the precise nesting/pipeline budget of the whole subtree once;
// deeper nodes only re-check the combined stack ceiling.
inline void require_expression_depth(std::size_t depth, const Expression& expr) {
    if (depth == 1) require_expression_budget(expr, 1, 0);
    if (depth > kMaxNativeExpressionTreeDepth) {
        throw std::runtime_error(
            "native expression tree depth limit exceeded (" +
            std::to_string(kMaxNativeExpressionTreeDepth) + ") at byte " +
            std::to_string(expr.offset));
    }
}

// The first native terminal-try slice has no exceptional CFG. Restrict
// protected return/guard expressions to primitive values or an addressable,
// ownership-checked class field read: no nested calls or ownership transfers.
bool nonthrowing_protected_read(const Expression& expr) {
    if (expr.kind == Expression::Kind::Integer ||
            expr.kind == Expression::Kind::Boolean ||
            expr.kind == Expression::Kind::Variable) return true;
    return expr.kind == Expression::Kind::Field && expr.left &&
           expr.left->kind == Expression::Kind::Variable;
}

// Arithmetic over checked scalar reads is nonthrowing. Never admit
// general calls, array mutations, ownership transfers, or suspension.
bool native_pure_scalar_tree(const Expression& expr, std::size_t depth = 1) {
    require_expression_depth(depth, expr);
    if (nonthrowing_protected_read(expr)) return true;
    if (expr.kind == Expression::Kind::Negate ||
            expr.kind == Expression::Kind::Abs ||
            expr.kind == Expression::Kind::LogicalNot)
        return expr.left && native_pure_scalar_tree(*expr.left, depth + 1);
    if (expr.kind == Expression::Kind::Add ||
            expr.kind == Expression::Kind::Subtract ||
            expr.kind == Expression::Kind::Multiply ||
            expr.kind == Expression::Kind::Remainder ||
            expr.kind == Expression::Kind::ShiftLeft ||
            expr.kind == Expression::Kind::ShiftRight ||
            expr.kind == Expression::Kind::ShiftUnsignedRight ||
            expr.kind == Expression::Kind::Modulo ||
            expr.kind == Expression::Kind::BitAnd ||
            expr.kind == Expression::Kind::BitOr ||
            expr.kind == Expression::Kind::BitXor ||
            expr.kind == Expression::Kind::Equal ||
            expr.kind == Expression::Kind::NotEqual ||
            expr.kind == Expression::Kind::Less ||
            expr.kind == Expression::Kind::LessEqual ||
            expr.kind == Expression::Kind::Greater ||
            expr.kind == Expression::Kind::GreaterEqual ||
            expr.kind == Expression::Kind::LogicalAnd ||
            expr.kind == Expression::Kind::LogicalOr ||
            expr.kind == Expression::Kind::LogicalXor)
        return expr.left && expr.right &&
            native_pure_scalar_tree(*expr.left, depth + 1) &&
            native_pure_scalar_tree(*expr.right, depth + 1);
    if (expr.kind == Expression::Kind::Conditional)
        return (expr.condition ||
                (expr.condition_lhs && expr.condition_rhs)) &&
            expr.when_true && expr.when_false &&
            (!expr.condition || native_pure_scalar_tree(*expr.condition, depth + 1)) &&
            (!expr.condition_lhs || native_pure_scalar_tree(*expr.condition_lhs, depth + 1)) &&
            (!expr.condition_rhs || native_pure_scalar_tree(*expr.condition_rhs, depth + 1)) &&
            native_pure_scalar_tree(*expr.when_true, depth + 1) &&
            native_pure_scalar_tree(*expr.when_false, depth + 1);
    return false;
}

// First native loop-continuation island: the loop owns no new lexical
// resources or actor effects, and every backedge sees the same stack slots.
// No calls, class/array ownership, defer, throw, suspension, or scoped locals
// can enter this CFG until path-sensitive drop/borrow proofs are available.
bool native_scalar_loop_body(const std::vector<Statement>& body,
                             std::size_t depth = 1) {
    if (depth > 16 || body.empty() || body.size() > 16) return false;
    for (const auto& stmt : body) {
        switch (stmt.kind) {
            case Statement::Kind::Break:
            case Statement::Kind::Continue:
                break;
            case Statement::Kind::ScalarWrite:
                if (stmt.receiver.empty() || !stmt.expression ||
                        !native_pure_scalar_tree(*stmt.expression))
                    return false;
                break;
            case Statement::Kind::Conditional:
                if (!stmt.condition ||
                        !native_pure_scalar_tree(*stmt.condition))
                    return false;
                if (!stmt.then_statements.empty() &&
                        !native_scalar_loop_body(stmt.then_statements, depth + 1))
                    return false;
                if (!stmt.else_statements.empty() &&
                        !native_scalar_loop_body(stmt.else_statements, depth + 1))
                    return false;
                break;
            case Statement::Kind::Loop:
                if (!native_scalar_loop_body(stmt.then_statements, depth + 1))
                    return false;
                break;
            default:
                return false;
        }
    }
    return true;
}

// Conservative first native const-evaluator admission: only literal and
// completely constant scalar operations. Runtime reads, calls, actor state,
// borrows and effects are never reclassified as compile-time expressions.
// Checked integer math is evaluated here for const overflow diagnostics.
std::optional<std::int64_t> native_const_integer_value(
        const Expression& expr, const std::vector<LocalBinding>& known,
        std::size_t depth = 1) {
    require_expression_depth(depth, expr);
    using K = Expression::Kind;
    if (expr.kind == K::Integer) return expr.integer;
    if (expr.kind == K::Variable) {
        // Look only at preceding fixed primitive const bindings. Runtime val,
        // let, imported globals, handles, and effects cannot be constexpr.
        auto found = std::find_if(known.rbegin(), known.rend(),
            [&](const LocalBinding& binding) { return binding.name == expr.name; });
        if (found == known.rend() || found->assignable || found->owner_mutable ||
                found->heap_owned || found->int_array || !found->class_name.empty() ||
                !found->sum_type.empty() || !found->initializer ||
                found->scalar_type != ScalarType::I64)
            return std::nullopt;
        return native_const_integer_value(*found->initializer, known, depth + 1);
    }
    // A checked identity cast is a typing proof, not a conversion: an
    // int-to-int cast of a compile-time value is the same compile-time value.
    if (expr.kind == K::Cast && expr.left && expr.cast_target == ScalarType::I64)
        return native_const_integer_value(*expr.left, known, depth + 1);
    if (expr.kind == K::Negate && expr.left) {
        const auto v = native_const_integer_value(*expr.left, known, depth + 1);
        if (!v) return std::nullopt;
        if (*v == std::numeric_limits<std::int64_t>::min())
            throw std::runtime_error("E_CONST_OVERFLOW: signed integer negate");
        return -*v;
    }
    if ((expr.kind == K::Add || expr.kind == K::Subtract ||
            expr.kind == K::Multiply) && expr.left && expr.right) {
        const auto a = native_const_integer_value(*expr.left, known, depth + 1);
        const auto b = native_const_integer_value(*expr.right, known, depth + 1);
        if (!a || !b) return std::nullopt;
        std::int64_t result = 0;
        bool overflow = false;
        if (expr.kind == K::Add) overflow = __builtin_add_overflow(*a, *b, &result);
        else if (expr.kind == K::Subtract) overflow = __builtin_sub_overflow(*a, *b, &result);
        else overflow = __builtin_mul_overflow(*a, *b, &result);
        if (overflow) throw std::runtime_error("E_CONST_OVERFLOW: signed integer arithmetic");
        return result;
    }
    return std::nullopt;
}

bool native_const_scalar_tree(
        const Expression& expr, const std::vector<LocalBinding>& known,
        std::size_t depth = 1) {
    require_expression_depth(depth, expr);
    using K = Expression::Kind;
    if (expr.kind == K::Integer || expr.kind == K::Boolean ||
            expr.kind == K::String) return true;
    if (expr.kind == K::Variable) {
        auto found = std::find_if(known.rbegin(), known.rend(),
            [&](const LocalBinding& binding) { return binding.name == expr.name; });
        return found != known.rend() && !found->assignable && !found->owner_mutable &&
                !found->heap_owned && !found->int_array && found->class_name.empty() &&
                found->sum_type.empty() && found->initializer &&
                native_const_scalar_tree(*found->initializer, known, depth + 1);
    }
    if (expr.kind == K::Negate && expr.left)
        return native_const_integer_value(expr, known, depth).has_value();
    if (expr.kind == K::LogicalNot && expr.left)
        return native_const_scalar_tree(*expr.left, known, depth + 1);
    // Identity casts preserve their operand value (checked by the scalar
    // type pass); constness is exactly the operand's constness.
    if (expr.kind == K::Cast && expr.left)
        return native_const_scalar_tree(*expr.left, known, depth + 1);
    if (expr.kind == K::Add || expr.kind == K::Subtract ||
            expr.kind == K::Multiply) {
        return native_const_integer_value(expr, known, depth).has_value();
    }
    if (expr.kind == K::Equal || expr.kind == K::NotEqual ||
            expr.kind == K::Less || expr.kind == K::LessEqual ||
            expr.kind == K::Greater || expr.kind == K::GreaterEqual ||
            expr.kind == K::LogicalAnd || expr.kind == K::LogicalOr ||
            expr.kind == K::LogicalXor) {
        return expr.left && expr.right &&
                native_const_scalar_tree(*expr.left, known, depth + 1) &&
                native_const_scalar_tree(*expr.right, known, depth + 1);
    }
    return false;
}

bool native_capture_free_task_tree(
        const Expression& expr, std::size_t depth = 1) {
    require_expression_depth(depth, expr);
    using K = Expression::Kind;
    if (expr.kind == K::Integer || expr.kind == K::Boolean) return true;
    if ((expr.kind == K::Negate || expr.kind == K::Abs || expr.kind == K::LogicalNot) && expr.left)
        return native_capture_free_task_tree(*expr.left, depth + 1);
    if ((expr.kind == K::Add || expr.kind == K::Subtract ||
            expr.kind == K::Multiply || expr.kind == K::ShiftLeft ||
            expr.kind == K::ShiftRight || expr.kind == K::ShiftUnsignedRight ||
            expr.kind == K::Equal ||
            expr.kind == K::NotEqual || expr.kind == K::Less ||
            expr.kind == K::LessEqual || expr.kind == K::Greater ||
            expr.kind == K::GreaterEqual || expr.kind == K::LogicalAnd ||
            expr.kind == K::LogicalOr || expr.kind == K::LogicalXor) &&
            expr.left && expr.right)
        return native_capture_free_task_tree(*expr.left, depth + 1) &&
            native_capture_free_task_tree(*expr.right, depth + 1);
    if (expr.kind == K::Conditional && expr.when_true && expr.when_false &&
            (expr.condition || (expr.condition_lhs && expr.condition_rhs)))
        return (!expr.condition ||
                    native_capture_free_task_tree(*expr.condition, depth + 1)) &&
            (!expr.condition_lhs ||
                    native_capture_free_task_tree(*expr.condition_lhs, depth + 1)) &&
            (!expr.condition_rhs ||
                    native_capture_free_task_tree(*expr.condition_rhs, depth + 1)) &&
            native_capture_free_task_tree(*expr.when_true, depth + 1) &&
            native_capture_free_task_tree(*expr.when_false, depth + 1);
    return false;
}

bool native_async_i64_tree(
        const Expression& expr,
        const std::string* allowed_parameter,
        std::size_t depth = 1) {
    require_expression_depth(depth, expr);
    using K = Expression::Kind;
    if (expr.kind == K::Integer || expr.kind == K::Boolean) return true;
    if (expr.kind == K::Variable)
        return allowed_parameter != nullptr &&
            expr.name == *allowed_parameter;
    if ((expr.kind == K::Negate || expr.kind == K::Abs || expr.kind == K::LogicalNot) && expr.left)
        return native_async_i64_tree(
            *expr.left, allowed_parameter, depth + 1);
    if ((expr.kind == K::Add || expr.kind == K::Subtract ||
            expr.kind == K::Multiply || expr.kind == K::ShiftLeft ||
            expr.kind == K::ShiftRight || expr.kind == K::ShiftUnsignedRight ||
            expr.kind == K::Equal ||
            expr.kind == K::NotEqual || expr.kind == K::Less ||
            expr.kind == K::LessEqual || expr.kind == K::Greater ||
            expr.kind == K::GreaterEqual || expr.kind == K::LogicalAnd ||
            expr.kind == K::LogicalOr || expr.kind == K::LogicalXor) &&
            expr.left && expr.right)
        return native_async_i64_tree(
                *expr.left, allowed_parameter, depth + 1) &&
            native_async_i64_tree(
                *expr.right, allowed_parameter, depth + 1);
    if (expr.kind == K::Conditional && expr.when_true && expr.when_false &&
            (expr.condition || (expr.condition_lhs && expr.condition_rhs)))
        return (!expr.condition ||
                    native_async_i64_tree(
                        *expr.condition, allowed_parameter, depth + 1)) &&
            (!expr.condition_lhs ||
                    native_async_i64_tree(
                        *expr.condition_lhs, allowed_parameter, depth + 1)) &&
            (!expr.condition_rhs ||
                    native_async_i64_tree(
                        *expr.condition_rhs, allowed_parameter, depth + 1)) &&
            native_async_i64_tree(
                *expr.when_true, allowed_parameter, depth + 1) &&
            native_async_i64_tree(
                *expr.when_false, allowed_parameter, depth + 1);
    return false;
}

struct NativeCallSignature {
    const Function* target = nullptr;
    std::vector<std::string> parameters;
    std::vector<GenericParameter> generics;
    std::vector<std::string> parameter_generic_types;
    std::vector<ScalarType> parameter_scalar_types;
    std::vector<bool> parameter_is_scalar;
    ScalarType return_type = ScalarType::I64;
    bool returns_void = false;
    bool async_source_i64 = false;
};
using NativeSignatures = std::unordered_map<
    std::string, std::unordered_map<std::size_t, NativeCallSignature>>;

// This proof is deliberately narrower than the general native scalar guard:
// an unpublished constructor can read only integer literals and its own
// explicitly typed scalar parameters, never arbitrary fields or operations.
bool native_constructor_scalar_tree(const Expression& expr,
                                    std::size_t depth = 1) {
    require_expression_depth(depth, expr);
    using Kind = Expression::Kind;
    if (expr.kind == Kind::Integer || expr.kind == Kind::Boolean || expr.kind == Kind::String ||
            expr.kind == Kind::Variable) return true;
    if (expr.kind == Kind::SumConstruct)
        return std::all_of(expr.arguments.begin(), expr.arguments.end(), [&](const auto& arg) {
            return native_constructor_scalar_tree(*arg, depth + 1);
        });
    if (expr.kind == Kind::Field)
        return expr.left && expr.left->kind == Kind::Variable;
    if (expr.kind == Kind::Negate || expr.kind == Kind::Abs || expr.kind == Kind::LogicalNot)
        return expr.left && native_constructor_scalar_tree(*expr.left, depth + 1);
    if (expr.kind == Kind::Add || expr.kind == Kind::Subtract ||
            expr.kind == Kind::Multiply || expr.kind == Kind::Remainder ||
            expr.kind == Kind::ShiftLeft || expr.kind == Kind::ShiftRight ||
            expr.kind == Kind::ShiftUnsignedRight ||
            expr.kind == Kind::Modulo || expr.kind == Kind::BitAnd || expr.kind == Kind::BitOr || expr.kind == Kind::BitXor ||
            expr.kind == Kind::Equal ||
            expr.kind == Kind::NotEqual || expr.kind == Kind::Less ||
            expr.kind == Kind::LessEqual || expr.kind == Kind::Greater ||
            expr.kind == Kind::GreaterEqual || expr.kind == Kind::LogicalAnd ||
            expr.kind == Kind::LogicalOr || expr.kind == Kind::LogicalXor)
        return expr.left && expr.right &&
            native_constructor_scalar_tree(*expr.left, depth + 1) &&
            native_constructor_scalar_tree(*expr.right, depth + 1);
    if (expr.kind == Kind::Conditional)
        return (expr.condition || (expr.condition_lhs && expr.condition_rhs)) &&
            expr.when_true && expr.when_false &&
            (!expr.condition || native_constructor_scalar_tree(*expr.condition, depth + 1)) &&
            (!expr.condition_lhs || native_constructor_scalar_tree(*expr.condition_lhs, depth + 1)) &&
            (!expr.condition_rhs || native_constructor_scalar_tree(*expr.condition_rhs, depth + 1)) &&
            native_constructor_scalar_tree(*expr.when_true, depth + 1) &&
            native_constructor_scalar_tree(*expr.when_false, depth + 1);
    return false;
}

std::unique_ptr<Expression> clone_native_expression(const Expression& source) {
    auto result = make_expression(source.kind, source.offset);
    result->integer = source.integer;
    result->boolean = source.boolean;
    result->resolved_type = source.resolved_type;
    result->cast_target = source.cast_target;
    result->resolved_class = source.resolved_class;
    result->name = source.name;
    result->console_receiver = source.console_receiver;
    result->console_target = source.console_target;
    result->console_argument_types = source.console_argument_types;
    result->argument_names = source.argument_names;
    result->named_pun = source.named_pun;
    result->type_arguments = source.type_arguments;
    result->type_arguments_present = source.type_arguments_present;
    result->sum_type = source.sum_type;
    result->pipeline_stage = source.pipeline_stage;
    auto clone = [](const std::unique_ptr<Expression>& value) {
        return value ? clone_native_expression(*value) : nullptr;
    };
    result->left = clone(source.left);
    result->right = clone(source.right);
    result->condition = clone(source.condition);
    result->condition_lhs = clone(source.condition_lhs);
    result->condition_rhs = clone(source.condition_rhs);
    result->when_true = clone(source.when_true);
    result->when_false = clone(source.when_false);
    for (const auto& argument : source.arguments)
        result->arguments.push_back(clone_native_expression(*argument));
    result->recur_names = source.recur_names;
    for (const auto& item : source.recur_initializers) result->recur_initializers.push_back(clone(item));
    for (const auto& item : source.recur_predicates) result->recur_predicates.push_back(clone(item));
    for (const auto& item : source.recur_results) result->recur_results.push_back(clone(item));
    for (const auto& item : source.recur_updates) result->recur_updates.push_back(clone(item));
    return result;
}

std::string native_dispatch_constant_key(const Expression& expr) {
    if (expr.kind == Expression::Kind::Integer)
        return "int:" + std::to_string(expr.integer);
    if (expr.kind == Expression::Kind::Boolean)
        return std::string("bool:") + (expr.boolean ? "true" : "false");
    if (expr.kind == Expression::Kind::String)
        return "string:" + expr.name;
    if (expr.kind == Expression::Kind::Negate && expr.left &&
            expr.left->kind == Expression::Kind::Integer &&
            expr.left->integer >= 0) {
        // Only a directly negated nonnegative literal is a scalar pattern.
        // Negating INT64_MIN would overflow signed i64 in the compiler host;
        // nested -(-INT64_MIN) must fail closed instead of hitting C++ UB.
        return "int:" + std::to_string(-expr.left->integer);
    }
    return {};
}

std::unique_ptr<Expression> native_dispatch_equal(
        const Expression& subject, const Expression& constant) {
    auto condition = make_expression(Expression::Kind::Equal, constant.offset);
    // Keep the compile-time literal on the left. The native string codegen
    // dispatches equality through ores_string_equal based on the left
    // operand's resolved scalar type; validation annotates String literals.
    condition->left = clone_native_expression(constant);
    condition->right = clone_native_expression(subject);
    return condition;
}

std::unique_ptr<Expression> native_dispatch_or(
        std::unique_ptr<Expression> left,
        std::unique_ptr<Expression> right,
        std::size_t offset) {
    if (!left) return right;
    auto condition = make_expression(Expression::Kind::LogicalOr, offset);
    condition->left = std::move(left);
    condition->right = std::move(right);
    return condition;
}

// A runtime callable's code/signature must never be forged as a nominal
// object or actor identity in the constrained native frontend.
bool callable_nominal_name(std::string_view name) {
    return name == "Callable" || name == "Fnc" || name == "Function"
            || name == "Routine" || name == "Method";
}
// Compiler-owned affine and synchronization type names must not be
// impersonated by guest aliases, actors or nominal class definitions.
bool native_ownership_intrinsic_name(std::string_view name) {
    return name == "Atomic" || name == "Box" || name == "Arc" ||
           name == "Weak";
}

// Entry is a compiler-owned nominal product in the Java/Graal frontend.
// Until the native backend has a real two-slot representation, projection
// ownership, value equality, transport traits and ABI tests, it must not be
// forgeable as an ordinary user class/actor nominal.
bool entry_builtin_name(std::string_view name) {
    return name == "Entry";
}

/*
 * The async-only I/O contract names a closed set of future standard-library
 * operations. Until the native frontend has typed I/O registry resolution,
 * suspension-aware effects and continuation lowering, user declarations must
 * not impersonate those spellings and thereby turn an unsupported I/O call
 * into an ordinary synchronous native function. This is intentionally NOT a
 * blanket "_async"/"_blocking" suffix reservation: ordinary user functions
 * such as pure_math_blocking remain legal.
 */
bool native_reserved_io_callable_name(std::string_view name) {
    const auto dot = name.rfind('.');
    if (dot != std::string_view::npos) name.remove_prefix(dot + 1);
    static constexpr std::string_view reserved[] = {
        "read_text",
        "write_text",
        "read_text_blocking",
        "read_text_async",
        "write_text_blocking",
        "write_text_async",
        "connect_blocking",
        "connect_async",
        "read_line_blocking",
        "read_line_async",
        "socket_write_text_blocking",
        "socket_write_text_async",
        "http_get_text_blocking",
        "http_get_text_async",
        "http_post_text_blocking",
        "http_post_text_async",
        "println_blocking",
        "println_async"
    };
    for (const auto candidate : reserved)
        if (name == candidate) return true;
    return false;
}

[[noreturn]] void reject_native_entry_boundary(std::size_t offset) {
    throw std::runtime_error(
        "native Entry<K,V> requires nominal product lowering and ownership parity"
        " at byte " + std::to_string(offset));
}

/*
 * Staged flat-namespace runtime slice. No runtime identifiers, function calls,
 * mutable locals or actor authorities may be smuggled through a literal tree.
 * The normal typed checker and LLVM signed-overflow intrinsics still run.
 */
bool namespace_literal_i64_arithmetic(const Expression& expr, std::size_t depth = 1) {
    if (depth > 64 || !expr.name.empty() || !expr.arguments.empty() ||
            !expr.argument_names.empty() || !expr.type_arguments.empty() ||
            expr.type_arguments_present || expr.condition || expr.condition_lhs ||
            expr.condition_rhs || expr.when_true || expr.when_false)
        return false;
    using K = Expression::Kind;
    switch (expr.kind) {
        case K::Integer:
            return !expr.left && !expr.right;
        case K::Negate:
            return expr.left && !expr.right &&
                   namespace_literal_i64_arithmetic(*expr.left, depth + 1);
        case K::Add:
        case K::Subtract:
        case K::Multiply:
            return expr.left && expr.right &&
                   namespace_literal_i64_arithmetic(*expr.left, depth + 1) &&
                   namespace_literal_i64_arithmetic(*expr.right, depth + 1);
        default:
            return false;
    }
}

/* First real native namespace execution slice: exactly one standalone, pure,
 * zero-arg scalar main returning checked literal arithmetic. Shared by the
 * default frontend gate and resolve_and_validate_program so the generic
 * validator admits exactly the same slice and nothing broader. */
bool namespace_checked_scalar_main(const Program& program) {
    return program.imports.empty()
        && program.functions.size() == 1
        && program.classes.empty() && program.actors.empty()
        && program.contracts.empty() && program.conforms.empty()
        && program.cooperative_loops.empty() && program.generators.empty()
        && program.type_only_declarations.empty()
        && program.functions.front().name == "main"
        && program.functions.front().parameters.empty()
        && program.functions.front().generic_parameters.empty()
        && !program.functions.front().returns_void
        && program.functions.front().return_type == ScalarType::I64
        && !program.functions.front().async_source_i64
        && !program.functions.front().has_declared_effects
        && program.functions.front().result
        && namespace_literal_i64_arithmetic(*program.functions.front().result)
        && program.functions.front().result->arguments.empty()
        && program.functions.front().locals.empty()
        && program.functions.front().statements.empty()
        && program.functions.front().early_returns.empty()
        && program.functions.front().actor_spawns.empty()
        && program.functions.front().actor_sends.empty()
        && program.functions.front().actor_stops.empty()
        && program.functions.front().source_tasks.empty()
        && program.functions.front().future_pipelines.empty()
        && program.functions.front().actor_field_writes.empty()
        && !program.functions.front().caught_throw_value;
}

class Parser {
public:
    explicit Parser(std::string_view source, bool experimental_owned_int,
                    bool experimental_rt_scalar_loop,
                    bool verified_namespace_metadata_only = false,
                    std::size_t unsafe_base_offset = 0,
                    bool experimental_pointer_int_aot = false, int language_version = 0,
                    bool relative_import_unit = false, bool native_continuation = false,
                    bool legacy_source = false)
        : source_(source),
          lexer_(source, unsafe_base_offset, experimental_pointer_int_aot,
                 native_continuation ? ChannelLexing::ClosedTask : ChannelLexing::Reject),
          token_(lexer_.next()),
          unsafe_base_offset_(unsafe_base_offset),
          experimental_owned_int_(experimental_owned_int),
          experimental_rt_scalar_loop_(experimental_rt_scalar_loop),
          language_version_(language_version),
          verified_namespace_metadata_only_(verified_namespace_metadata_only),
          experimental_pointer_int_aot_(experimental_pointer_int_aot),
          relative_import_unit_(relative_import_unit),
          legacy_source_(legacy_source) {
        if (language_version_ < 0 || language_version_ > 2)
            throw std::runtime_error("E_LANGUAGE_VERSION: expected 1 or 2");
        if (!experimental_pointer_int_aot_) reject_unlowered_with_update();
    }

    // Shared by the ordinary callable parser and the closed aggregate
    // lowerer. A two-token "byval p" or "rebind p" can name a nominal
    // type. Neither that spelling nor a name-first binding is a modifier.
    void read_passing_prefix(Parameter& parameter, bool allow_rebind) {
        auto marker=[&](std::string_view word) {
            if (token_.kind!=Kind::Identifier || token_.text!=word) return false;
            auto look=lexer_;
            if (look.next().kind!=Kind::Identifier) return false;
            const auto after=look.next();
            if (after.text=="," || after.text==")") return false;
            advance();
            return true;
        };
        parameter.rebindable=allow_rebind && marker("rebind");
        if (marker("byval")) {
            parameter.passing=Parameter::Passing::Direct;
            parameter.mode=Parameter::Mode::Borrow;
        }
    }

    std::string direct_pair_module() {
        auto probe = lexer_;
        auto item = token_;
        for (unsigned i=0; item.kind!=Kind::End; ++i) {
            if (i>=2048 || (item.kind!=Kind::Identifier && item.kind!=Kind::Integer && item.kind!=Kind::Symbol))
                fail("E_BYVAL_TOKEN: unsupported token or budget");
            item=probe.next();
        }
        auto name = [&]() {
            const auto n=identifier();
            if (n.size()>64 || n.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")!=std::string::npos ||
                n=="u64" || n=="main")
                fail("E_BYVAL_NAME: unsupported identifier");
            return n;
        };
        auto read_marker = [&]() {
                const auto end=token_.offset+6;
                advance();
                if (token_.text!="!" || token_.offset!=end || end+1>=source_.size() ||
                    !std::isspace(static_cast<unsigned char>(source_[end+1])))
                    fail("E_BYVAL_BORROW: expected attached borrow! and whitespace");
                advance();
        };
        struct Signature {
            unsigned prefix;
            std::optional<Parameter> loan;
            std::optional<Parameter> second;
            atto::direct_pair::Plan plan;
            std::string result_type;
        };
        std::unordered_map<std::string,Signature> signatures;
        // SysV INTEGER slots are eight bytes. Validate member alignment at
        // every nesting boundary so no implicit padding enters a slot.
        auto width=[](std::string_view t) -> unsigned {
            if (t=="i32" || t=="u32") return 4;
            if (t=="i64" || t=="u64") return 8;
            return 0;
        };
        struct Leaf { std::string path, type; unsigned offset; };
        struct Layout {
            std::vector<Leaf> paths;
            unsigned depth=0, bytes=0, alignment=1;
        };
        std::unordered_map<std::string,Layout> layouts;
        std::string type;
        do {
            require("define"); require("struct");
            type=name();
            if (width(type) || layouts.count(type) || layouts.size()>=16)
                fail("E_BYVAL_LAYOUT: duplicate or excess struct");
            require("as");
            Layout layout;
            std::unordered_set<std::string> fields;
            while (!accept("end")) {
                const std::string member_type(token_.text);
                const auto size=width(member_type);
                const Layout* nested=nullptr;
                if (!size) {
                    const auto found=layouts.find(std::string(token_.text));
                    if (found==layouts.end())
                        fail("E_BYVAL_LAYOUT: expected integer or earlier complete struct");
                    nested=&found->second;
                }
                advance();
                const auto field=name();
                if (!fields.insert(field).second)
                    fail("E_BYVAL_LAYOUT: duplicate field");
                require(";");
                if (layout.paths.size()+(nested ? nested->paths.size() : 1)>8)
                    fail("E_BYVAL_LAYOUT: more than eight integer leaves");
                const auto alignment=nested ? nested->alignment : size;
                if (layout.bytes%alignment) fail("E_BYVAL_LAYOUT: interior padding");
                layout.alignment=std::max(layout.alignment,alignment);
                if (nested) {
                    if (nested->depth>=4) fail("E_BYVAL_LAYOUT: nesting exceeds four levels");
                    layout.depth=std::max(layout.depth,nested->depth+1);
                    for (const auto& child:nested->paths)
                        layout.paths.push_back({field+"."+child.path,child.type,layout.bytes+child.offset});
                } else layout.paths.push_back({field,member_type,layout.bytes});
                layout.bytes+=nested ? nested->bytes : size;
            }
            if (layout.paths.empty()) fail("E_BYVAL_LAYOUT: empty aggregate");
            if (layout.bytes%layout.alignment) fail("E_BYVAL_LAYOUT: tail padding");
            layouts.emplace(type,std::move(layout));
        } while (token_.text=="define");
        const auto& aggregate=layouts.at(type);
        const auto& paths=aggregate.paths;
        if (aggregate.alignment!=8 || aggregate.bytes<16)
            fail("E_BYVAL_LAYOUT: root requires two or more aligned eightbytes");
        const unsigned words=aggregate.bytes/8;
        std::unordered_set<std::string> checked_ops;
        std::unordered_map<std::string,std::unordered_set<std::string>> dependencies;
        std::string ir="target triple = \"x86_64-unknown-linux-gnu\"\n%Pair = type { i64";
        for (std::size_t i=1; i<words; ++i) ir+=", i64";
        ir+=" }\n";
        // Parse each header with the same grammar in both passes.
        auto function = [&](bool collect) {
            require("fnc");
            auto symbol=name();
            if (collect && (signatures.count(symbol) || signatures.size()>=32))
                fail("E_BYVAL_SYMBOL: duplicate or excess export");
            require("(");
            std::unordered_set<std::string> bindings;
            std::unordered_map<std::string,unsigned> scalars;
            bool scalar_only=false;
            while (accept("u64")) {
                const auto scalar=name();
                scalars.emplace(scalar,static_cast<unsigned>(bindings.size()));
                if (!bindings.insert(scalar).second || bindings.size()>9)
                    fail("E_BYVAL_PREFIX: duplicate or excess scalar");
                if (token_.text==")") { scalar_only=true; break; }
                require(",");
            }
            const auto count=static_cast<unsigned>(bindings.size());
            // In this closed profile the declared aggregate has only integer leaves,
            // no identity or drop glue, no escaping operations and only
            // synchronous reads. AUTO can therefore select the same direct
            // layout as required by byval. Never generalize by size alone.
            auto read_pair_type = [&](bool second_pair) {
                Parameter formal;
                formal.mode=Parameter::Mode::Borrow;
                read_passing_prefix(formal, !second_pair);
                if (token_.text=="borrow" && (type!="borrow" || peek_next().text=="!"))
                    read_marker();
                if (token_.text!=type) {
                    if (token_.text=="byref") fail("E_BYVAL_MODE: byref is not a parameter modifier");
                    if (token_.text=="mut" || token_.text=="take" || token_.text=="share" ||
                        token_.text=="copy" || token_.text=="move" ||
                        token_.text=="byval" || token_.text=="rebind")
                        fail("E_BYVAL_MODE: expected read-only pair");
                    fail(second_pair ? "E_BYVAL_LAYOUT: expected matching replacement type" :
                                       "E_BYVAL_LAYOUT: expected declared pair");
                }
                require(type);
                formal.class_name=type;
                formal.name=name();
                return formal;
            };
            std::optional<Parameter> first_formal;
            if (!scalar_only) first_formal=read_pair_type(false);
            const std::string root=first_formal ? first_formal->name : "";
            if (first_formal && !bindings.insert(root).second) fail("E_BYVAL_NAME: duplicate parameter");
            const bool two_pairs=accept(",");
            std::optional<Parameter> second_formal;
            std::string replacement;
            if (two_pairs) {
                second_formal=read_pair_type(true);
                replacement=second_formal->name;
                if (!bindings.insert(replacement).second)
                    fail("E_BYVAL_NAME: duplicate replacement parameter");
            }
            require(")");
            if (!accept(":")) require("->"); // canonical formatter output
            const std::string result_type(token_.text);
            if (!width(result_type)) fail("E_BYVAL_TYPE: expected integer result");
            advance();
            const std::string bits=width(result_type)==4 ? "i32" : "i64";
            require("{");
            if (collect) {
                const auto plan=atto::direct_pair::Plan::classify(atto::direct_pair::Target::sysv64,count,words);
                signatures.emplace(symbol,Signature{count,first_formal,second_formal,plan,result_type});
                while (token_.kind!=Kind::End && token_.text!="}") {
                    if (token_.text=="{") fail("E_BYVAL_BODY: nested block");
                    advance();
                }
                require("}");
                return;
            }
            const auto& plan=signatures.at(symbol).plan;
            auto& calls=dependencies[symbol];
            auto scalar_operand = [&]() -> std::string {
                if (token_.kind==Kind::Integer) {
                    const auto literal=token_.text;
                    std::uint64_t value=0;
                    const auto end=literal.data()+literal.size();
                    const auto parsed=std::from_chars(literal.data(),end,value);
                    if (parsed.ec!=std::errc{} || parsed.ptr!=end ||
                        (literal.size()>1 && literal.front()=='0'))
                        fail("E_BYVAL_LITERAL: expected canonical decimal u64");
                    advance();
                    return std::to_string(value);
                } else {
                    const auto arg=scalars.find(name());
                    if (arg==scalars.end()) fail("E_BYVAL_SCALAR: expected u64 input");
                    return "%a"+std::to_string(arg->second);
                }
            };
            // Only pure u64 equality is allowed. Both candidate loans
            // must outlive the return even if the guard is constant.
            const bool conditional=accept("if");
            std::string guard;
            if (conditional) {
                if (!two_pairs) fail("E_BYVAL_REPLACEMENT: missing second pair");
                const auto lhs=scalar_operand();
                require("eq");
                const auto rhs=scalar_operand();
                require("do");
                guard=" %change = icmp eq i64 "+lhs+", "+rhs+"\n";
            }
            bool switched=false;
            if (first_formal && token_.text=="set" && peek_next().text==root) {
                advance();
                require(root);
                if (token_.text==".") fail("E_BYVAL_ACCESS: read-only pair field");
                if (!first_formal->rebindable) fail("E_BYVAL_FIXED: fixed parameter binding");
                require_binding_arrow();
                if (token_.text=="borrow" && peek_next().text=="!") read_marker();
                if (!two_pairs || name()!=replacement)
                    fail("E_BYVAL_REPLACEMENT: expected second incoming pair");
                require(";");
                switched=!conditional;
            } else if (conditional) {
                fail("E_BYVAL_BRANCH: expected assignment to first pair");
            }
            if (conditional) require("fi");
            if (!accept("return")) fail("E_BYVAL_ACCESS: expected a read-only return");
            // A second integer pair fits only if four GPRs remained before
            // the first pair. A failed pair allocation cannot split or free
            // enough registers for the next pair. Both loans remain live.
            const bool active_stack=switched ? plan.second_stack() : plan.stack();
            // Only an initial assignment is admitted. Name the selected SSA
            // inputs directly without modifying the caller's argument slots.
            std::string signature;
            if (scalar_only) {
                for (unsigned i=0; i<count; ++i) {
                    if (i) signature+=", ";
                    signature+="i64 %a"+std::to_string(i);
                }
            } else signature=conditional ? plan.conditional_formals() :
                (two_pairs ? plan.two_pair_formals(switched) : plan.operands(true));
            ir+="define "+bits+" @atto_pair_"+symbol+"("+signature+") {\n";
            if (conditional) ir+=guard+plan.select_pair();
            // After an unconditional rebind both names denote the same loan.
            // A guarded rebind selects the first slot without replacing the second.
            auto secondary=[&](std::string_view id) {
                return two_pairs && id==replacement && !switched;
            };
            auto live=[&](std::string_view id) {
                return first_formal && (id==root || (two_pairs && id==replacement));
            };
            auto stacked=[&](bool other) { return other ? plan.second_stack() : active_stack; };
            auto pointer=[&](bool other) -> std::string {
                return other ? (conditional?"%right":"%unused") : "%p";
            };
            auto registers=[&](bool other) -> std::string {
                return other ? (conditional?"%r":"%u") : "%";
            };
            // Share conversions per immutable source, independent of target position.
            bool converted[2]={false,false};
            auto forward_loan=[&](bool other,bool to_stack) -> std::string {
                const bool from_stack=stacked(other);
                const auto ptr=pointer(other);
                const auto stem=registers(other);
                const std::string x=from_stack && other ? "%alt.x" : stem+"x";
                const std::string y=from_stack && other ? "%alt.y" : stem+"y";
                const std::string addr=other && !from_stack ? "%alt.p" : ptr;
                if (from_stack!=to_stack && !converted[other]) {
                    converted[other]=true;
                    const std::string slot=other ? "%alt.second" : "%second";
                    if (to_stack) ir+=" "+addr+" = alloca %Pair, align 8\n";
                    ir+=" "+slot+" = getelementptr %Pair, ptr "+addr+", i32 0, i32 1\n";
                    if (to_stack) {
                        ir+=" store i64 "+x+", ptr "+addr+", align 8\n";
                        ir+=" store i64 "+y+", ptr "+slot+", align 8\n";
                    } else {
                        ir+=" "+x+" = load i64, ptr "+addr+", align 8\n";
                        ir+=" "+y+" = load i64, ptr "+slot+", align 8\n";
                    }
                }
                return to_stack ? "ptr byval(%Pair) align 8 "+addr : "i64 "+x+", i64 "+y;
            };
            auto projection=[&](bool other,const std::string& suffix,std::string_view expected) -> std::string {
                if (token_.text==";") fail("E_BYVAL_ESCAPE: expected field, cannot return incoming pair");
                require(".");
                auto field=name();
                while (accept(".")) field+="."+name();
                const auto member=std::find_if(paths.begin(),paths.end(),
                    [&](const Leaf& leaf){ return leaf.path==field; });
                if (member==paths.end()) fail("E_BYVAL_FIELD: unknown member");
                if (member->type!=expected)
                    fail("E_BYVAL_TYPE: projection width or signedness mismatch");
                const unsigned slot=member->offset/8;
                std::string value;
                if (stacked(other)) {
                    ir+=" %addr"+suffix+" = getelementptr %Pair, ptr "+pointer(other)+", i32 0, i32 ";
                    ir+=std::to_string(slot);
                    ir+="\n %value"+suffix+" = load i64, ptr %addr"+suffix+", align 8\n";
                    value="%value"+suffix;
                } else value=registers(other)+(slot==0?"x":"y");
                if (width(expected)==8) return value;
                // Little-endian x86-64. Keep the low or high half as raw i32.
                if (member->offset%8) {
                    ir+=" %high"+suffix+" = lshr i64 "+value+", 32\n";
                    value="%high"+suffix;
                }
                ir+=" %part"+suffix+" = trunc i64 "+value+" to i32\n";
                return "%part"+suffix;
            };
            auto operand=[&](const std::string& suffix) -> std::string {
                const auto source=name();
                if (accept("(")) {
                    // Resolve against all declarations. Every edge preserves
                    // the read loan and returns a scalar, so there is no escape.
                    const auto callee=signatures.find(source);
                    if (callee==signatures.end() || bindings.count(source))
                        fail("E_BYVAL_CALLEE: expected unshadowed definition");
                    calls.insert(source);
                    const auto& contract=callee->second;
                    if (contract.result_type!=result_type)
                        fail("E_BYVAL_TYPE: call result signedness mismatch");
                    if (!contract.loan) {
                        std::string args;
                        for (unsigned i=0; i<contract.prefix; ++i) {
                            if (i) { require(","); args+=", "; }
                            if (live(token_.text) && peek_next().text==".") {
                                const bool other=secondary(token_.text);
                                advance();
                                args+="i64 "+projection(other,suffix+".arg"+std::to_string(i),"u64");
                            } else args+="i64 "+scalar_operand();
                        }
                        require(")");
                        ir+=" %result"+suffix+" = call "+bits+" @atto_pair_"+source+"("+args+")\n";
                        return "%result"+suffix;
                    }
                    if (!first_formal || contract.loan->mode!=Parameter::Mode::Borrow ||
                        contract.loan->class_name!=first_formal->class_name)
                        fail("E_BYVAL_ORIGIN: incompatible read loan");
                    const auto& target=contract.plan;
                    std::string args;
                    for (unsigned i=0; i<contract.prefix; ++i) {
                        args+="i64 "+scalar_operand()+", ";
                        require(",");
                    }
                    if (token_.text=="borrow" && peek_next().text=="!") read_marker();
                    if (!live(token_.text) || token_.kind!=Kind::Identifier)
                        fail("E_BYVAL_ORIGIN: expected incoming read loan");
                    const bool first_other=secondary(token_.text);
                    advance();
                    args+=forward_loan(first_other,target.stack());
                    if (contract.second) {
                        require(",");
                        if (contract.second->mode!=Parameter::Mode::Borrow ||
                            contract.second->class_name!=first_formal->class_name)
                            fail("E_BYVAL_ORIGIN: incompatible second read loan");
                        if (token_.text=="borrow" && peek_next().text=="!") read_marker();
                        const bool other=secondary(token_.text);
                        if (token_.kind!=Kind::Identifier || !live(token_.text))
                            fail("E_BYVAL_ORIGIN: expected live read loan for second argument");
                        advance();
                        args+=", "+forward_loan(other,target.second_stack());
                    }
                    require(")");
                    ir+=" %result"+suffix+" = call "+bits+" @atto_pair_"+source+"("+args+")\n";
                    return "%result"+suffix;
                } else if (live(source)) {
                    return projection(secondary(source),suffix,result_type);
                } else {
                    const auto scalar=scalars.find(source);
                    if (scalar==scalars.end() || (token_.text!=";" && token_.text!="+" && token_.text!="*"))
                        fail("E_BYVAL_ORIGIN: wrong root");
                    if (result_type!="u64") fail("E_BYVAL_TYPE: scalar prefix requires u64");
                    return "%a"+std::to_string(scalar->second);
                }
            };
            // Emit a separate continuation for each checked operation.
            // No later operand executes on an overflow path.
            unsigned serial=0, operation=0;
            auto read_operand=[&]() {
                const auto index=serial++;
                return operand(index==0 ? std::string{} : "."+std::to_string(index));
            };
            auto arithmetic=[&](bool multiply,const std::string& lhs,const std::string& rhs) {
                const auto id=std::to_string(++operation);
                const std::string op=result_type.front()=='i' ? (multiply?"smul":"sadd") : (multiply?"umul":"uadd");
                checked_ops.insert(op+bits);
                ir+=" %arith"+id+" = call { "+bits+", i1 } @llvm."+op+".with.overflow."+bits+"("+bits+" "+lhs+", "+bits+" "+rhs+")\n";
                ir+=" %overflow"+id+" = extractvalue { "+bits+", i1 } %arith"+id+", 1\n";
                ir+=" br i1 %overflow"+id+", label %trap"+id+", label %ok"+id+"\n";
                ir+="trap"+id+":\n call void @llvm.trap()\n unreachable\nok"+id+":\n";
                ir+=" %total"+id+" = extractvalue { "+bits+", i1 } %arith"+id+", 0\n";
                return "%total"+id;
            };
            auto product=[&]() {
                auto value=read_operand();
                while (accept("*")) {
                    const auto rhs=read_operand();
                    value=arithmetic(true,value,rhs);
                }
                return value;
            };
            auto result=product();
            while (accept("+")) {
                const auto rhs=product();
                result=arithmetic(false,result,rhs);
            }
            ir+=" ret "+bits+" "+result+"\n";
            require(";"); require("}");
            ir+="}\n";
        };
        const auto start_lexer=lexer_;
        const auto start_token=token_;
        const auto start_end=last_token_end_;
        do { function(true); } while (token_.kind!=Kind::End);
        lexer_=start_lexer;
        token_=start_token;
        last_token_end_=start_end;
        do { function(false); } while (token_.kind!=Kind::End);

        // Check even unused exports before releasing any IR. At most 32 passes.
        std::unordered_set<std::string> resolved;
        while (resolved.size()<signatures.size()) {
            const auto before=resolved.size();
            for (const auto& [caller,targets]:dependencies)
                if (std::all_of(targets.begin(),targets.end(),
                                [&](const auto& target){ return resolved.count(target)!=0; }))
                    resolved.insert(caller);
            if (resolved.size()==before) fail("E_BYVAL_CALLEE: recursive call cycle");
        }
        for (const std::string bits:{"i64","i32"})
            for (const std::string op:{"uadd","umul","sadd","smul"})
                if (checked_ops.count(op+bits))
                    ir+="declare { "+bits+", i1 } @llvm."+op+".with.overflow."+bits+"("+bits+", "+bits+")\n";
        if (!checked_ops.empty()) ir+="declare void @llvm.trap()\n";
        return ir;
    }

    NamedRecursiveScalarPlan named_recursive_scalar() {
        using namespace backend::named_recursive;
        // Preflight the canonical token stream, so quoted data can never
        // satisfy keyword/punctuation matches in the closed grammar.
        auto probe=lexer_;
        auto item=token_;
        std::size_t count=0;
        while(item.kind!=Kind::End){
            if(++count>2048||item.kind==Kind::String||item.kind==Kind::Template||item.kind==Kind::PipeString)
                fail("E_NAMED_STAGE_PROFILE: token budget or quoted token");
            item=probe.next();
        }
        NamedRecursiveScalarPlan plan;
        require("pub");require("fnc");require("main");require("(");require(")");
        if(!accept(":"))require("->");
        require("int");require("{");require_return_marker();
        plan.input=signed_integer_literal();
        require("|>");require("fnc");
        const auto self=identifier();
        require("(");require("int");const auto param=identifier();require(")");
        if(self==param||self=="_"||param=="_"||self=="main"||self=="on"||param=="on")
            fail("E_NAMED_STAGE_NAME: distinct lexical identifiers required");
        if(!accept(":"))require("->");
        require("int");require("{");require_return_marker();
        auto& stage=plan.stage;
        auto add=[&](Node n){
            if(stage.nodes.size()>=128)fail("E_NAMED_STAGE_BUDGET: node limit");
            stage.nodes.push_back(n);return stage.nodes.size()-1;
        };
        std::function<std::size_t(unsigned,int)> expr;
        expr=[&](unsigned depth,int minimum)->std::size_t{
            if(depth>16)fail("E_NAMED_STAGE_BUDGET: expression nesting");
            std::size_t left;
            if(token_.kind==Kind::Integer ||
                (token_.text=="-"&&peek_next().kind==Kind::Integer)){
                left=add({Op::literal,0,0,signed_integer_literal()});
            }else if(accept("-")){
                auto zero=add({Op::literal});
                auto rhs=expr(depth+1,30);
                left=add({Op::sub,zero,rhs});
            }else if(accept("(")){
                left=expr(depth+1,0);require(")");
            }else{
                const auto name=identifier();
                if(name==param)left=add({Op::parameter});
                else if(name==self){
                    require("(");auto arg=expr(depth+1,0);require(")");
                    left=add({Op::self,arg});
                }else fail("E_NAMED_STAGE_CLOSED_INT: unknown lexical reference");
            }
            for(;;){
                const auto op=token_.text;
                const int precedence=op=="*"?20:op=="+"||op=="-"?10:-1;
                if(precedence<minimum)return left;
                advance();
                const auto right=expr(depth+1,precedence+1);
                left=add({op=="*"?Op::mul:op=="+"?Op::add:Op::sub,left,right});
            }
        };
        if(accept("match")){
            if(identifier()!=param)fail("E_NAMED_STAGE_MATCH: immutable parameter subject required");
            require("over");
            while(!accept("end")){
                if(stage.arms.size()>=16)fail("E_NAMED_STAGE_MATCH: arm budget");
                require("on");
                std::optional<std::int64_t> key;
                if(!accept("_"))key=signed_integer_literal();
                require("->");
                const auto body=expr(0,0);
                stage.arms.push_back({key,body});
                if(!accept(",")&&token_.text!="end")
                    fail("E_NAMED_STAGE_MATCH: expected comma or end");
            }
        }else stage.arms.push_back({std::nullopt,expr(0,0)});
        accept(";");require("}");accept(";");require("}");
        if(token_.kind!=Kind::End)fail("E_NAMED_STAGE_PROFILE: standalone main required");
        if(!valid(stage))fail("E_NAMED_STAGE_GRAPH: invalid closed scalar graph");
        return plan;
    }

    Program parse_native_continuation() {
        if (source_.size() > 16384) fail("native continuation source budget exceeded");
        if (token_.text == "async" || peek_next().text == "async")
            return parse_native_iterator();
        using Operation = NativeContinuationProgram::Operation;
        NativeContinuationProgram task;
        auto int_parameter = [&] { require("<"); require("int"); require(">"); };
        auto typed_immutable_binding = [&] {
            require("val");
            require("int");
            return identifier();
        };
        auto same_channel = [&](const std::string& name) {
            if (identifier() != name) fail("native channel task requires its own channel endpoint");
        };

        continuation_main_header();
        if (token_.text == "val") {
            Lexer probe = lexer_;
            (void)probe.next(); // binding name
            if (probe.next().text == "=" && probe.next().text == "SharedMutex") {
                require("val");
                continuation_gate_ = identifier();
                require("="); require("SharedMutex"); require("."); require("new");
                require("("); require("0"); require(")"); require(";");
                task.critical_gate = true;
            }
        }
        const bool has_channel = token_.text == "val" && peek_next().text == "Channel";
        const bool has_child = has_channel ||
            (token_.text == "val" && peek_next().text == "TaskFuture");
        if (!has_child) {
            ContinuationLocals scalars;
            std::unordered_set<std::string> seen{continuation_gate_};
            parse_continuation_statements(task.root, true, scalars, seen);
            require("return"); task.root.result = continuation_scalar(scalars); require(";");
            return finish_continuation_program(std::move(task));
        }
        std::string channel;
        if (has_channel) {
            task.data_channel = true;
            require("val"); require("Channel"); int_parameter();
            channel = identifier();
            if (channel == continuation_gate_) fail("native continuation gate cannot be shadowed");
            require("="); require("Channel"); require("."); require("new"); int_parameter();
            require("(");
            if (token_.kind != Kind::Integer) fail("native channel capacity requires an integer literal");
            const auto capacity = primary();
            if (capacity->kind != Expression::Kind::Integer || capacity->integer < 0 ||
                    capacity->integer > ORES_SOURCE_CONT_MAX_CAPACITY)
                fail("native channel capacity must be an integer literal from 0 through 64");
            task.capacity = static_cast<std::uint32_t>(capacity->integer);
            require(")"); require(";");
        }

        require("val"); require("TaskFuture"); int_parameter();
        const auto child = identifier();
        if (child == channel || child == continuation_gate_)
            fail("native task cannot shadow its channel or gate");
        require("="); require("task"); int_parameter(); require("{");
        if (!has_channel) {
            continuation_join_required_ = true;
            return parse_structured_scalar_child(std::move(task), child);
        }
        auto probe = lexer_;
        for (auto token = token_; token.kind != Kind::End;) {
            const auto next = probe.next();
            if (token.text == "nb" && (next.text == "readch" || next.text == "writech"))
                return parse_channel_futures(std::move(task), channel, child);
            token = next;
        }
        ContinuationLocals child_scalars;
        std::unordered_set<std::string> child_names{channel, child, continuation_gate_};
        std::size_t writes = 0;
        while (token_.text != "return") {
            parse_continuation_statements(task.child, false, child_scalars, child_names);
            if (token_.text == "return") break;
            if (accept("writech")) { same_channel(channel); require(","); }
            else { same_channel(channel); require_continuation_direction("<"); }
            append_continuation_step(task.child,
                {Operation::Write, {}, continuation_scalar(child_scalars)});
            ++writes;
            require(";");
        }
        if (writes == 0) fail("native channel task requires at least one write");
        require("return"); task.child.result = continuation_scalar(child_scalars);
        require(";"); require("}"); require(";");

        std::unordered_set<std::string> seen{channel, child, continuation_gate_};
        ContinuationLocals scalars;
        for (std::size_t i = 0; i < writes; ++i) {
            parse_continuation_statements(task.root, true, scalars, seen);
            std::string outcome;
            if (accept("val")) {
                outcome = identifier();
                if (accept("=")) {
                    require("readch");
                } else {
                    require_continuation_direction("<");
                }
                same_channel(channel);
            } else {
                same_channel(channel);
                require_continuation_direction(">");
                require("val");
                outcome = identifier();
            }
            if (!seen.insert(outcome).second) fail("duplicate native channel task binding");
            require(";");
            // Keep the checked result in source. In this closed scope only a
            // committed read can reach this unwrap; a terminal wake fails.
            auto received = typed_immutable_binding();
            require("=");
            if (identifier() != outcome) fail("native channel task must explicitly unwrap its read outcome");
            for (int i = 0; i < 2; ++i) { require("."); require("unwrap"); require("("); require(")"); }
            require(";");
            if (!seen.insert(received).second) fail("duplicate native channel task binding");
            scalars.emplace(received, ContinuationLocal{});
            append_continuation_step(task.root, {Operation::Read, std::move(received), {}});
        }
        parse_continuation_statements(task.root, true, scalars, seen, true);
        auto joined = typed_immutable_binding();
        if (!seen.insert(joined).second) fail("duplicate native channel task binding");
        scalars.emplace(joined, ContinuationLocal{});
        require("="); require("await");
        if (identifier() != child) fail("native channel task requires awaiting its own child");
        require(";");
        append_continuation_step(task.root, {Operation::Join, std::move(joined), {}});
        parse_continuation_statements(task.root, true, scalars, seen);
        require("return"); task.root.result = continuation_scalar(scalars); require(";");
        return finish_continuation_program(std::move(task));
    }

    Program parse_structured_scalar_child(NativeContinuationProgram task, const std::string& child) {
        using Operation = NativeContinuationProgram::Operation;
        const std::unordered_set<std::string> authorities{
            "sleep", "sleep_blocking", "readable", "std"
        };
        if (authorities.count(child) || authorities.count(continuation_gate_))
            fail("native structured scope cannot shadow a runtime intrinsic");
        auto reserved = authorities;
        reserved.insert(child);
        reserved.insert(continuation_gate_);
        auto child_names = reserved;
        ContinuationLocals child_locals;
        parse_continuation_statements(task.child, false, child_locals, child_names);
        require_return_marker();
        task.child.result = continuation_scalar(child_locals);
        require(";"); require("}"); require(";");

        ContinuationLocals root_locals;
        parse_continuation_statements(task.root, true, root_locals, reserved, true);
        const auto join_child = [&](const std::string& binding) {
            require("await");
            if (identifier() != child) fail("native structured scope must join its own child");
            require(";");
            append_continuation_step(task.root, {Operation::Join, binding, {}});
            continuation_join_seen_ = true;
        };
        if (accept("return") || accept("^")) {
            const std::string slot = "$joined_child";
            join_child(slot);
            task.root.result = make_expression(Expression::Kind::Variable, token_.offset);
            task.root.result->name = slot;
        } else {
            require("val"); require("int");
            const auto binding = identifier();
            if (!reserved.insert(binding).second) fail("duplicate native continuation binding");
            require("=");
            join_child(binding);
            root_locals.emplace(binding, ContinuationLocal{});
            parse_continuation_statements(task.root, true, root_locals, reserved, true);
            if (token_.text == "val") fail("E_TASK_RESULT_CONSUMED: child already joined");
            require_return_marker();
            task.root.result = continuation_scalar(root_locals);
            require(";");
        }
        return finish_continuation_program(std::move(task));
    }

    Program finish_continuation_program(NativeContinuationProgram task) {
        require("}");
        if (token_.kind != Kind::End) fail("native continuation requires standalone main");

        Program program;
        program.native_continuation = std::move(task);
        return program;
    }

    // Visible names and their mutability. Nested blocks copy visibility
    // while reserving distinct slots for the lifetime of the activation.
    struct ContinuationLocal {
        bool writable = false;
        ScalarType type = ScalarType::I64;
    };
    using ContinuationLocals = std::unordered_map<std::string, ContinuationLocal>;

    void require_continuation_direction(std::string_view angle) {
        const auto next = peek_next();
        if (token_.text != angle || next.text != angle || next.offset != token_.offset + 1)
            fail("native channel I/O requires adjacent direction tokens");
        advance(); advance();
    }

    Program parse_channel_futures(NativeContinuationProgram task,
            const std::string& channel, const std::string& child) {
        using Operation = NativeContinuationProgram::Operation;
        struct Future { std::size_t id; bool write; };
        std::size_t reads = 0, writes = 0;
        task.channel_futures = true;
        auto checked_read_type = [&] {
            require("Result"); require("<"); require("Option"); require("<"); require("int");
            require(">"); require(","); require("IoError"); require(">");
        };
        auto endpoint = [&] {
            if (identifier() != channel) fail("native channel Future requires its own endpoint");
        };
        auto intrinsic = [](std::string_view name) {
            return name == "sleep" || name == "readable" || name == "std" ||
                name == "sleep_blocking";
        };
        if (intrinsic(channel) || intrinsic(child) || intrinsic(continuation_gate_))
            fail("native channel Future scope cannot shadow a runtime intrinsic");
        auto frame = [&](NativeContinuationProgram::Activation& activation, bool root) {
            ContinuationLocals locals;
            std::unordered_set<std::string> names{channel, child, continuation_gate_};
            std::unordered_map<std::string, Future> futures;
            std::size_t issued = 0;
            bool joined = false;
            auto bind = [&](const std::string& name) {
                if (intrinsic(name) || !names.insert(name).second)
                    fail("duplicate or reserved native channel Future binding");
            };
            auto consume = [&](bool write) {
                const auto name = identifier();
                const auto future = futures.find(name);
                if (future == futures.end() || future->second.write != write)
                    fail("E_CHANNEL_RECEIPT: expected an unconsumed Future of the required payload");
                const auto id = future->second.id;
                futures.erase(future);
                return id;
            };
            auto read = [&](const std::string& outcome, std::size_t receipt) {
                require(";");
                require("val"); require("int"); auto value = identifier(); bind(value);
                require("=");
                if (identifier() != outcome)
                    fail("native channel task must explicitly unwrap its read outcome");
                for (int i = 0; i < 2; ++i) {
                    require("."); require("unwrap"); require("("); require(")");
                }
                require(";");
                locals.emplace(value, ContinuationLocal{});
                append_continuation_step(activation,
                    {receipt ? Operation::AwaitChannel : Operation::Read, std::move(value), {}, 0, receipt});
            };

            while (token_.text != "return") {
                if (parse_continuation_step(activation, root)) continue;
                if (accept("await")) {
                    const auto receipt = consume(true);
                    require(";");
                    append_continuation_step(activation, {Operation::AwaitChannel, {}, {}, 0, receipt});
                } else if (accept("val")) {
                    if (accept("Future")) {
                        require("<");
                        const bool write = accept("void");
                        if (!write) checked_read_type();
                        require(">");
                        const auto name = identifier(); bind(name);
                        if (++issued > ORES_SOURCE_CONT_MAX_CHANNEL_FUTURES)
                            fail("E_CHANNEL_RECEIPT: native frame exceeds its channel Future budget");
                        futures.emplace(name, Future{issued, write});
                        require("="); require("nb");
                        require(write ? "writech" : "readch"); endpoint();
                        std::unique_ptr<Expression> value;
                        if (write) {
                            require(","); value = continuation_scalar(locals); ++writes;
                        } else {
                            ++reads;
                        }
                        require(";");
                        append_continuation_step(activation,
                            {write ? Operation::BeginWrite : Operation::BeginRead, {}, std::move(value), 0, issued});
                    } else if (accept("int")) {
                        auto result = identifier(); bind(result);
                        require("="); require("await");
                        if (!root || joined || identifier() != child)
                            fail("native channel scope requires one join of its own child");
                        require(";");
                        joined = true;
                        locals.emplace(result, ContinuationLocal{});
                        append_continuation_step(activation, {Operation::Join, std::move(result), {}});
                    } else {
                        const auto outcome = identifier(); bind(outcome);
                        require("=");
                        if (accept("await")) read(outcome, consume(false));
                        else {
                            require("readch"); endpoint(); ++reads;
                            read(outcome, 0);
                        }
                    }
                } else if (accept("writech")) {
                    endpoint(); require(",");
                    append_continuation_step(activation, {Operation::Write, {}, continuation_scalar(locals)});
                    require(";"); ++writes;
                } else {
                    endpoint();
                    if (token_.text == ">") {
                        require_continuation_direction(">"); require("val");
                        const auto outcome = identifier(); bind(outcome); ++reads;
                        read(outcome, 0);
                    } else {
                        require_continuation_direction("<");
                        append_continuation_step(activation, {Operation::Write, {}, continuation_scalar(locals)});
                        require(";"); ++writes;
                    }
                }
            }
            if (!futures.empty())
                fail("E_CHANNEL_RECEIPT: all submitted Futures must be awaited before return");
            if (root && !joined) fail("native channel scope must join its child");
            require("return"); activation.result = continuation_scalar(locals); require(";");
        };

        frame(task.child, false);
        require("}"); require(";");
        frame(task.root, true);
        if (!writes || reads != writes) fail("native channel scope requires one read for each write");
        return finish_continuation_program(std::move(task));
    }

    struct IteratorContext {
        /* Empty for the producer. All pulls target the consumer's one owner. */
        std::string owner;
    };

    void continuation_main_header() {
        require("pub"); require("suspends"); require("fnc"); require("main");
        require("("); require(")"); require(":"); require("int");
        if (accept("using")) { require("io"); require(","); require("suspend"); }
        require("{");
    }

    Program parse_native_iterator() {
        NativeContinuationProgram program;
        program.async_iterator = true;
        native_iterator_projection_ = true;
        accept("pub"); require("async"); require("gen"); require("*");
        const auto generator = identifier();
        if (types::protected_core_identity(generator))
            fail("E_PRELUDE_SPOOF: generator cannot replace compiler-owned core identity");
        require("("); require(")"); require(":");
        require("AsyncIterator"); require("<"); require("int"); require(">");
        require("{");
        const IteratorContext producer;
        ContinuationLocals producer_locals;
        std::unordered_set<std::string> producer_names;
        parse_continuation_statements(
            program.child, false, producer_locals, producer_names, false, 0, &producer);
        if (accept("return")) require(";");
        require("}");
        if (token_.kind == Kind::End)
            fail("native async gen* requires scheduler-owned async iterator continuation lowering with a source consumer");
        program.child.result = make_expression(Expression::Kind::Integer, token_.offset);

        continuation_main_header();
        require("val"); require("AsyncIterator"); require("<"); require("int"); require(">");
        const IteratorContext consumer{identifier()};
        require("=");
        if (identifier() != generator) fail("native async iterator requires its local generator");
        require("("); require(")"); require(";");
        ContinuationLocals consumer_locals;
        std::unordered_set<std::string> consumer_names{consumer.owner};
        parse_continuation_statements(
            program.root, true, consumer_locals, consumer_names, false, 0, &consumer);
        require("return"); program.root.result = continuation_scalar(consumer_locals); require(";");
        return finish_continuation_program(std::move(program));
    }

    bool parse_iterator_statement(NativeContinuationProgram::Activation& activation,
            ContinuationLocals& locals, std::unordered_set<std::string>& reserved,
            const IteratorContext& iterator) {
        using Operation = NativeContinuationProgram::Operation;
        if (iterator.owner.empty()) {
            if (!accept("yield")) return false;
            auto item = continuation_scalar(locals);
            require(";");
            append_continuation_step(activation, {Operation::Yield, {}, std::move(item)});
            return true;
        }
        auto call_owner = [&](const char* method) {
            require("await");
            if (identifier() != iterator.owner) fail("native async iterator operation requires its owner");
            require("."); require(method); require("("); require(")"); require(";");
        };
        if (token_.text == "val" && peek_next().text == "IteratorResult") {
            require("val"); require("IteratorResult"); require("<"); require("int"); require(">");
            auto binding = identifier();
            if (!reserved.insert(binding).second) fail("duplicate native iterator result");
            require("=");
            call_owner("next");
            locals.emplace(binding + ".value", ContinuationLocal{});
            locals.emplace(binding + ".done", ContinuationLocal{false, ScalarType::Bool});
            append_continuation_step(activation, {Operation::IteratorNext, std::move(binding), {}});
            return true;
        }
        if (token_.text == "await" && peek_next().text == iterator.owner) {
            call_owner("close");
            append_continuation_step(activation, {Operation::IteratorClose, {}, {}});
            return true;
        }
        return false;
    }

    void append_continuation_step(NativeContinuationProgram::Activation& activation,
                                  NativeContinuationProgram::Step step) {
        if (activation.steps.size() >= ORES_SOURCE_CONT_MAX_STEPS)
            fail("native continuation exceeds its control-flow limit");
        activation.steps.push_back(std::move(step));
    }

    void parse_continuation_statements(NativeContinuationProgram::Activation& activation,
            bool root, ContinuationLocals& locals, std::unordered_set<std::string>& reserved,
            bool stop_at_join = false, unsigned depth = 0,
            const IteratorContext* iterator = nullptr, bool guarded = false) {
        using Operation = NativeContinuationProgram::Operation;
        if (depth == 16) fail("native continuation block nesting limit exceeded");
        for (;;) {
            if (parse_continuation_step(activation, root)
                || (iterator && parse_iterator_statement(activation, locals, reserved, *iterator))) {
                if (guarded) fail("E_CRITICAL_BODY_EFFECT: protected body cannot suspend");
                continue;
            }
            if (accept("critical")) {
                if (guarded) fail("E_CRITICAL_BODY_EFFECT: nested critical is unavailable");
                if (continuation_gate_.empty() || identifier() != continuation_gate_)
                    fail("E_CRITICAL_GATE_TYPE: critical requires its scoped SharedMutex<int>");
                append_continuation_step(activation, {Operation::CriticalEnter, {}, {}});
                require("{");
                auto scoped = locals;
                parse_continuation_statements(activation, root, scoped, reserved, false,
                    depth + 1, nullptr, true);
                require("}");
                append_continuation_step(activation, {Operation::CriticalLeave, {}, {}});
                continue;
            }
            if (guarded && accept("return")) {
                if (!root) fail("native continuation child must preserve its terminal return");
                if (continuation_join_required_ && !continuation_join_seen_)
                    fail("native structured scope cannot return from a guard before joining its child");
                auto value = continuation_scalar(locals);
                require(";");
                if (token_.text != "}") fail("unreachable statement after critical return");
                append_continuation_step(activation, {Operation::CriticalReturn, {}, std::move(value)});
                return;
            }
            const bool loop = token_.text == "while";
            if (loop && guarded) fail("E_CRITICAL_BODY_EFFECT: protected body requires bounded control flow");
            if (loop || token_.text == "if") {
                advance();
                require("(");
                auto condition = continuation_scalar(locals, ScalarType::Bool);
                require(")");
                const std::size_t branch = activation.steps.size();
                append_continuation_step(activation, {Operation::Branch, {}, std::move(condition)});
                auto block = [&] {
                    require("{");
                    auto scoped = locals;
                    parse_continuation_statements(
                        activation, root, scoped, reserved, false, depth + 1, iterator, guarded);
                    require("}");
                };
                block();
                if (loop) {
                    append_continuation_step(activation, {Operation::Backedge, {}, {}, 0, branch});
                    activation.steps[branch].target = activation.steps.size();
                } else {
                    if (accept("else")) {
                        const std::size_t jump = activation.steps.size();
                        append_continuation_step(activation, {Operation::Jump, {}, {}});
                        activation.steps[branch].target = activation.steps.size();
                        block();
                        activation.steps[jump].target = activation.steps.size();
                    } else {
                        activation.steps[branch].target = activation.steps.size();
                    }
                    require("fi");
                }
                continue;
            }
            const bool declare = (token_.text == "let" || token_.text == "val")
                && peek_next().text == "int";
            if (declare && stop_at_join && token_.text == "val") {
                Lexer probe = lexer_;
                (void)probe.next(); // int
                (void)probe.next(); // result name
                if (probe.next().text == "=" && probe.next().text == "await") return;
            }
            if (!declare && (token_.kind != Kind::Identifier || peek_next().text != "=")) return;
            const bool mutable_local = token_.text == "let";
            if (declare) { advance(); require("int"); }
            auto name = identifier();
            if (declare) {
                if (!reserved.insert(name).second) fail("duplicate native continuation binding");
            } else if (!locals.count(name) || !locals.at(name).writable) {
                fail("native continuation assignment requires a mutable local");
            }
            require("=");
            auto value = continuation_scalar(locals);
            require(";");
            if (declare) locals.emplace(name, ContinuationLocal{mutable_local});
            append_continuation_step(activation, {Operation::Store, std::move(name), std::move(value)});
        }
    }

    std::uint64_t duration_literal_ns() {
        if (token_.kind != Kind::Integer)
            fail("E_DURATION_TYPE: sleep requires an unsigned duration literal");
        const auto number = token_;
        advance();
        if (token_.kind != Kind::Identifier ||
                token_.offset != number.offset + number.text.size())
            fail("E_DURATION_LITERAL: duration suffix must be contiguous");
        static const std::unordered_map<std::string_view, std::uint64_t> units{
            {"ns", 1}, {"us", 1000}, {"ms", 1000000}, {"s", 1000000000},
            {"min", 60000000000ull}, {"h", 3600000000000ull}
        };
        const auto unit = units.find(token_.text);
        if (unit == units.end()) fail("E_DURATION_LITERAL: unknown duration unit");
        std::string digits;
        bool previous_digit = false;
        for (const auto ch : number.text) {
            if (ch == '_') {
                if (!previous_digit) fail("E_DURATION_LITERAL: invalid digit separator");
                previous_digit = false;
            } else {
                digits.push_back(ch);
                previous_digit = true;
            }
        }
        if (!previous_digit) fail("E_DURATION_LITERAL: invalid digit separator");
        std::uint64_t value = 0;
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size() ||
                value > std::numeric_limits<std::uint64_t>::max() / unit->second)
            fail("E_DURATION_RANGE: duration nanoseconds exceed uint64");
        advance();
        return value * unit->second;
    }

    bool parse_continuation_step(NativeContinuationProgram::Activation& activation, bool root) {
        using Operation = NativeContinuationProgram::Operation;
        const auto next = peek_next().text;
        const bool awaits = token_.text == "await" &&
            (next == "sleep" || next == "std" || next == "readable");
        const bool cooperate = token_.text == "rt" && next == "cooperate";
        if (!awaits && !cooperate && token_.text != "sleep_blocking") return false;
        if (cooperate) {
            require("rt"); require("cooperate"); require(";");
            append_continuation_step(activation, {Operation::Cooperate, {}, {}});
            return true;
        }
        if (awaits) require("await");
        if (accept("readable")) {
            if (!root) fail("native readable requires trusted root stdin");
            require("("); require("0"); require(")"); require(";");
            append_continuation_step(activation, {Operation::Readable, {}, {}});
            return true;
        }
        if (awaits) {
            if (accept("std")) { require("."); require("time"); require("."); }
            require("sleep");
        } else {
            require("sleep_blocking");
        }
        require("(");
        const auto delay = duration_literal_ns();
        require(")"); require(";");
        append_continuation_step(activation, {Operation::Sleep, {}, {}, delay});
        return true;
    }

    std::unique_ptr<Expression> continuation_scalar(
            const ContinuationLocals& locals, ScalarType result = ScalarType::I64) {
        auto value = expression();
        auto is_scalar = [&](auto&& self, Expression& node, unsigned depth) -> bool {
            if (depth == 64) return false;
            const Expression* field = &node;
            if (node.kind == Expression::Kind::ArrayCall && node.name == "unwrap"
                && node.arguments.empty() && node.left && node.left->name == "value")
                field = node.left.get();
            if (field->kind == Expression::Kind::Field &&
                ((field == &node && field->name == "done") || field != &node) &&
                field->left && field->left->kind == Expression::Kind::Variable) {
                const auto slot = field->left->name + "." + field->name;
                if (locals.count(slot)) {
                    node.kind = Expression::Kind::Variable;
                    node.name = slot;
                    node.left.reset();
                    return true;
                }
            }
            switch (node.kind) {
                case Expression::Kind::Integer: return true;
                case Expression::Kind::Boolean: return true;
                case Expression::Kind::Variable: return locals.count(node.name) != 0;
                case Expression::Kind::Negate: return self(self, *node.left, depth + 1);
                case Expression::Kind::LogicalNot: return self(self, *node.left, depth + 1);
                case Expression::Kind::Add:
                case Expression::Kind::Subtract:
                case Expression::Kind::Multiply:
                case Expression::Kind::Equal: case Expression::Kind::NotEqual:
                case Expression::Kind::Less: case Expression::Kind::LessEqual:
                case Expression::Kind::Greater: case Expression::Kind::GreaterEqual:
                case Expression::Kind::LogicalAnd: case Expression::Kind::LogicalOr:
                    return self(self, *node.left, depth + 1) && self(self, *node.right, depth + 1);
                default: return false;
            }
        };
        if (!is_scalar(is_scalar, *value, 0)) fail("native continuation requires an owned scalar expression");
        std::unordered_map<std::string, ScalarType> types;
        for (const auto& local : locals) types.emplace(local.first, local.second.type);
        if (validate_scalar_expression(*value, types, {}) != result)
            fail("native continuation scalar expression type mismatch");
        return value;
    }

    // Bounded declaration-only Par pilot. Reuse the production lexer and
    // never turn a syntactically valid graph into an executable guest.
    // The separate legacy scalar mailbox pilot is not a reply protocol.
    std::vector<std::string> par_protocol_declaration_preflight(bool unary_rows = false) {
        auto is_word = [&](std::string_view w) {
            return token_.kind == Kind::Identifier && token_.text == w;
        };
        auto take_word = [&](std::string_view w) {
            if (!is_word(w)) return false;
            advance();
            return true;
        };
        auto need_word = [&](std::string_view w) {
            if (!take_word(w)) fail("E_PROTOCOL_SYNTAX: expected " + std::string(w));
        };
        auto take_symbol = [&](std::string_view w) {
            if (token_.kind != Kind::Symbol || token_.text != w) return false;
            advance();
            return true;
        };
        auto name = [&]() {
            if (token_.kind != Kind::Identifier || token_.text.empty() ||
                    token_.text.size() > 80)
                fail("E_PROTOCOL_SYNTAX: expected bounded identifier");
            static const std::unordered_set<std::string_view> words{
                "define", "protocol", "state", "initial", "terminal", "on",
                "sends", "receives", "replies", "streams", "as", "end", "pub",
                "fnc", "actor", "if", "return", "let", "val", "const", "true", "false"
            };
            const auto spelling = token_.text;
            if (words.count(spelling) || reserved(spelling))
                fail("E_PROTOCOL_SYNTAX: reserved protocol identifier");
            const auto alpha = [](char c) {
                return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
            };
            if (!alpha(spelling.front()) ||
                    !std::all_of(spelling.begin(), spelling.end(), [&](char c) {
                        return alpha(c) || (c >= '0' && c <= '9');
                    }))
                fail("E_PROTOCOL_SYNTAX: expected ASCII nominal identifier");
            std::string result(spelling);
            advance();
            return result;
        };
        need_word("define");
        need_word("protocol");
        const auto protocol = name();
        bool has_header = false;
        std::unordered_set<std::string> sends, receives, states, terminals;
        while (is_word("sends") || is_word("receives")) {
            const bool outgoing = take_word("sends");
            if (!outgoing) need_word("receives");
            has_header = true;
            auto& inventory = outgoing ? sends : receives;
            do {
                if (!inventory.insert(name()).second)
                    fail("E_PROTOCOL_DUPLICATE: duplicate header message");
                if (sends.size() + receives.size() > 512)
                    fail("E_PROTOCOL_BUDGET: header inventory exceeds limit");
            } while (take_symbol(","));
            (void)take_symbol(";");
        }
        need_word("as");
        std::optional<std::string> initial;
        struct Edge { std::string from, request, to, response, payload; bool unary; };
        std::vector<Edge> edges;
        std::unordered_set<std::string> pairs, graph_sends, graph_receives;
        auto add_state = [&](const std::string& state) {
            if (!states.insert(state).second)
                fail("E_PROTOCOL_DUPLICATE: duplicate state");
            if (states.size() > 64) fail("E_PROTOCOL_BUDGET: state limit");
        };
        while (!take_word("end")) {
            if (take_word("initial")) {
                if (initial) fail("E_PROTOCOL_DUPLICATE: duplicate initial");
                initial = name();
            } else if (take_word("terminal")) {
                need_word("state");
                const auto state = name();
                add_state(state);
                terminals.insert(state);
            } else {
                // Protocol-local states are members, not file declarations.
                need_word("state");
                const auto state = name();
                add_state(state);
                need_word("as");
                if (take_word("terminal")) {
                    (void)take_symbol(";");
                    if (!take_word("end"))
                        fail("E_PROTOCOL_STATE: terminal marker must be sole item");
                    terminals.insert(state);
                } else {
                    while (!take_word("end")) {
                        if (is_word("terminal"))
                            fail("E_PROTOCOL_STATE: terminal marker must be sole item");
                        need_word("on");
                        auto request = name();
                        std::string payload;
                        if (take_symbol("(")) {
                            if (!take_symbol(")")) {
                                payload = name();
                                if (!take_symbol(")")) fail("E_PROTOCOL_SYNTAX: expected closing parenthesis");
                            }
                        }
                        if (!take_symbol("->")) fail("E_PROTOCOL_SYNTAX: expected transition arrow");
                        auto target = name();
                        const bool unary = take_word("replies");
                        if (!unary && !take_word("streams"))
                            fail("E_PROTOCOL_REPLY_REQUIRED: expected replies or streams");
                        auto response = name();
                        if (!pairs.insert(state + ":" + request).second)
                            fail("E_PROTOCOL_DUPLICATE: duplicate state/message");
                        graph_sends.insert(request);
                        graph_receives.insert(response);
                        edges.push_back({state, std::move(request), std::move(target), std::move(response), std::move(payload), unary});
                        if (edges.size() > 256) fail("E_PROTOCOL_BUDGET: transition limit");
                        (void)take_symbol(";");
                    }
                }
            }
            (void)take_symbol(";");
        }
        if (!initial || !states.count(*initial) || terminals.empty() ||
                terminals.count(*initial) || edges.empty())
            fail("E_PROTOCOL_STATE: invalid initial, terminal or empty graph");
        for (const auto& edge : edges)
            if (!states.count(edge.to) || terminals.count(edge.from))
                fail("E_PROTOCOL_STATE: unknown target or terminal outgoing edge");
        std::unordered_set<std::string> reachable{*initial}, can_finish = terminals;
        bool changed;
        do {
            changed = false;
            for (const auto& edge : edges) {
                if (reachable.count(edge.from)) changed |= reachable.insert(edge.to).second;
                if (can_finish.count(edge.to)) changed |= can_finish.insert(edge.from).second;
            }
        } while (changed);
        if (reachable != states || can_finish != states)
            fail("E_PROTOCOL_STATE: unreachable state or no path to terminal");
        if (has_header && (sends != graph_sends || receives != graph_receives))
            fail("E_PROTOCOL_HEADER_MISMATCH: inventory disagrees with client graph");
        // Read client transitions only in the ordinary compiler. Graph export
        // remains declaration-scoped. No successful path authorizes emission.
        if (!unary_rows && is_word("define") && peek_next().text == "actor") {
            auto unsupported = [&]() {
                fail("E_PROTOCOL_CFG_UNSUPPORTED: expected a straight-line unary session");
            };
            auto word = [&](std::string_view w) { if (!take_word(w)) unsupported(); };
            auto sym = [&](std::string_view w) { if (!take_symbol(w)) unsupported(); };
            word("define"); word("actor");
            const auto actor = name();
            word("implements"); word(protocol); word("as"); word("end");
            word("pub"); word("fnc"); word("main"); sym("("); sym(")");
            if (!take_symbol(":")) sym("->");
            word("int"); sym("{");

            std::unordered_map<std::string, std::string> handles;
            std::unordered_map<std::string, const Edge*> pending;
            std::unordered_set<std::string> used;
            auto affine = [&]() { fail("E_PROTOCOL_AFFINE_HANDLE: duplicate or consumed binding"); };
            auto fresh = [&](const std::string& id) {
                if (id == "_" || !used.insert(id).second) affine();
                if (used.size() > 4096) fail("E_PROTOCOL_BUDGET: client binding limit");
            };
            auto incomplete = [&]() { fail("E_PROTOCOL_TERMINAL_INCOMPLETE: expected terminal completion"); };
            while (!take_word("return")) {
                if (!take_word("val")) {
                    if (is_word("spawn") || is_word("await")) unsupported();
                    const auto owner = name();
                    if (!used.count(owner)) unsupported();
                    sym("."); word("complete_protocol"); sym("("); sym(")"); sym(";");
                    const auto h = handles.find(owner);
                    if (h == handles.end()) affine();
                    if (!terminals.count(h->second)) incomplete();
                    handles.erase(h);
                    continue;
                }
                if (take_symbol("(")) {
                    if (!take_word("_")) fresh(name());
                    const auto annotation = take_symbol(":") ? name() : std::string{};
                    sym(",");
                    const auto next = name();
                    fresh(next);
                    sym(")"); sym("="); word("await");
                    const auto ticket = name();
                    const auto p = pending.find(ticket);
                    if (p == pending.end() || !take_symbol("?"))
                        fail("E_PROTOCOL_REPLY_REQUIRED: expected checked pending reply");
                    sym(";");
                    if (!annotation.empty() && annotation != p->second->response)
                        fail("E_PROTOCOL_REPLY_MISMATCH: wrong nominal reply");
                    handles.emplace(next, p->second->to);
                    pending.erase(p);
                    continue;
                }
                const auto binding = name();
                fresh(binding);
                sym("=");
                if (take_word("await")) {
                    word("spawn"); word(actor); sym("("); sym(")"); sym(";");
                    handles.emplace(binding, *initial);
                    continue;
                }
                if (is_word("spawn") || token_.kind != Kind::Identifier) unsupported();
                const auto owner = name();
                sym("."); word("call"); sym("(");
                const auto request = name();
                sym("("); sym(")"); sym(")"); sym(";");
                const auto h = handles.find(owner);
                if (h == handles.end()) affine();
                const auto edge = std::find_if(edges.begin(), edges.end(), [&](const Edge& e) {
                    return e.from == h->second && e.request == request;
                });
                if (edge == edges.end())
                    fail("E_PROTOCOL_ILLEGAL_MESSAGE_STATE: message unavailable in current state");
                if (!edge->unary || !edge->payload.empty()) unsupported();
                pending.emplace(binding, &*edge);
                handles.erase(h);
            }
            if (!pending.empty()) fail("E_PROTOCOL_REPLY_REQUIRED: outstanding reply");
            if (!handles.empty()) incomplete();
            if (token_.kind != Kind::Integer) unsupported();
            advance(); sym(";"); sym("}");
            if (token_.kind != Kind::End) unsupported();
        }
        if (!unary_rows) return {};
        std::unordered_map<std::string, std::pair<std::string, std::string>> signatures;
        std::vector<std::string> rows;
        const auto node = [&](const std::string& state) { return "state:" + protocol + ":" + state; };
        for (const auto& edge : edges) {
            if (!edge.unary)
                fail("E_PROTOCOL_REPLY_MISMATCH: streaming declaration cannot be projected as unary");
            const auto signature = std::make_pair(edge.payload, edge.response);
            const auto inserted = signatures.emplace(edge.request, signature);
            if (!inserted.second && inserted.first->second != signature)
                fail("E_PROTOCOL_REPLY_MISMATCH: inconsistent request signature");
            const auto pending = "pending:" + protocol + ":" + edge.from + ":" + edge.request;
            rows.push_back("client\t" + node(edge.from) + "\tsend\t" + edge.request + "\t" + pending);
            rows.push_back("client\t" + pending + "\treceive\t" + edge.response + "\t" + node(edge.to));
            rows.push_back("server\t" + node(edge.from) + "\treceive\t" + edge.request + "\t" + pending);
            rows.push_back("server\t" + pending + "\tsend\t" + edge.response + "\t" + node(edge.to));
        }
        std::sort(rows.begin(), rows.end());
        return rows;
    }

    Program parse_strict_i64() {
        strict_i64_ = true;
        Program program;
        while (token_.text == "define" &&
                (peek_next().text == "dimension" || peek_next().text == "unit"))
            quantity_declaration();
        if (!at_refined_quantity_alias())
            fail("E_VERIFY_UNSUPPORTED: strict refinement profile required");
        parse_verified_functions(program, false);
        return program;
    }

    Program parse(bool protocol_actor_library = false) {
        Program program;
        if (token_.kind == Kind::Identifier && token_.text == "define") {
            auto lookahead = lexer_;
            const auto kind = lookahead.next();
            if (kind.kind == Kind::Identifier && kind.text == "protocol") {
                (void)par_protocol_declaration_preflight();
                fail("E_PROTOCOL_RUNTIME_UNSUPPORTED: protocol runtime lowering unavailable");
            }
        }
        if (experimental_pointer_int_aot_) {
            // One canonical native scanner for both ordinary scalar programs
            // and nominal Pointer<int>. Never feed bytes through an alternate
            // source lexer or allow opaque strings to spoof keyword tokens.
            std::vector<pointer_int_aot::Token> tokens;
            while (token_.kind != Kind::End) {
                if (tokens.size() >= 2048)
                    pointer_int_aot::reject("token budget exceeded", token_.offset);
                if (token_.kind == Kind::String ||
                        token_.kind == Kind::Template || token_.kind == Kind::PipeString)
                    pointer_int_aot::reject("quoted string/template not admitted as a pointer token",
                                            token_.offset);
                if (token_.text == "&")
                    pointer_int_aot::reject("unsupported token (no unary address-of)",
                                            token_.offset);
                tokens.push_back({std::string(token_.text), token_.offset,
                                  token_.kind == Kind::Integer});
                advance();
            }
            tokens.push_back({"<eof>", token_.offset, false});
            program.pointer_int_plan = std::make_unique<pointer_int_aot::Plan>(
                pointer_int_aot::Parser(std::move(tokens)).parse());
            return program;
        }
        // Initial bounded AOT slice: private file-header descriptors only.
        // Conservatively reserve the native parser's recognized token spellings
        // and Java's declaration-kind inventory. This is a local admission
        // list, not a change to the general identifier grammar.
        // These descriptors never become a runtime object or a new IR kind.
        std::unordered_set<std::string> local_class_kinds;
        std::unordered_map<std::string, std::size_t> provisional_kinds;
        auto parse_kind_descriptor = [&]() {
            const auto origin = token_.offset;
            require("keyword");
            static const std::unordered_set<std::string> reserved_kinds = {
                "Actor", "ActorGroup", "ActorGroupJoinCapability", "ActorMaxThreads", "ActorRef", "Array",
                "Box", "CExportU32", "Const", "Entry", "Error", "Future",
                "GpuArray", "GpuReadBuffer", "GpuWriteBuffer", "HIGH", "Integer", "InvertedArray",
                "Iterator", "LOW", "List", "MEDIUM", "Map", "Math",
                "MaxActorThreads", "Option", "Pair", "Record", "Result", "SelectCase",
                "SelectPlan", "Set", "String", "Syntax", "Task", "Tuple",
                "Vector", "Xor", "_", "abstract", "activity", "actor",
                "alias", "and", "annotation", "any", "array_commit_filled", "as",
                "ashr", "async", "await", "bool", "borrow", "break",
                "capability", "case", "catch", "class", "component", "conforms",
                "console", "const", "constructor", "container", "continue", "contract",
                "cooperate", "cpu", "critical", "declare", "default", "defer",
                "define", "derive", "dimension", "do", "duplex", "elif",
                "else", "end", "enum", "eq", "erase_swap", "event",
                "export", "extends", "extension", "extern", "external", "f32",
                "f64", "false", "fi", "final", "finally", "first",
                "fnc", "for", "forward", "from", "function", "gen",
                "generator", "get", "get_ready", "gpu", "grain", "guard",
                "http", "i64", "if", "ifnot", "impl", "implements",
                "import", "infer", "info", "int", "interface", "internal",
                "inverted", "isoactor", "isolated", "kernel", "keyword", "launch",
                "let", "log", "loop", "macro", "mailman", "main",
                "match", "max", "maybe", "method", "min", "model",
                "module", "mtd", "mut", "namespace", "nb", "neq",
                "new", "of", "on", "over", "owned", "panic",
                "panics", "pattern", "pipe", "pkg", "private", "protected",
                "protocol", "proxy", "pub", "pure", "push", "quantum",
                "queue", "quote", "raise", "raises", "readable", "readch",
                "receive", "receives", "record", "recover", "requires", "return",
                "routine", "rpipe", "rt", "scheduler", "select", "self",
                "sends", "serial", "service", "set", "share", "shared",
                "shared_bytes", "singleton", "sleep", "span", "spawn", "state",
                "static", "std", "stdio", "stop", "string", "struct",
                "structural", "supervisor", "suspend", "suspends", "switch", "take",
                "task", "tcp", "telemetry", "then", "thread", "throw",
                "throws", "trait", "transform", "trap", "true", "try",
                "tuple", "type", "u64", "unit", "unknown", "unless",
                "untrusted", "use", "using", "val", "virtual", "void",
                "websocket", "when", "while", "with", "with_capacity", "workflow",
                "writable", "writech", "ws", "yield"
            };
            if (token_.kind != Kind::Identifier || reserved(token_.text) ||
                    reserved_kinds.count(std::string(token_.text)) || token_.text.size() > 128)
                fail("NATIVE_KIND_NAME_UNSUPPORTED: reserved declaration kind or invalid identifier");
            std::string name = identifier();
            auto provisional = provisional_kinds.find(name);
            if (provisional != provisional_kinds.end() && provisional->second == origin) {
                provisional_kinds.erase(provisional);
            } else {
                if (local_class_kinds.size() >= 128)
                    fail("NATIVE_KIND_BUDGET: at most 128 local descriptors");
                if (!local_class_kinds.insert(name).second)
                    fail("NATIVE_KIND_DUPLICATE: duplicate local descriptor");
            }
            if (token_.kind != Kind::Identifier) fail("NATIVE_KIND_HEADER_UNSUPPORTED: expected as token");
            require("as");
            if (token_.kind != Kind::Identifier || !accept("class"))
                fail("NATIVE_KIND_BASE_UNSUPPORTED: ordinary class only");
            if (token_.kind != Kind::Identifier || token_.text != "end")
                fail("NATIVE_KIND_CONTRACT_UNSUPPORTED: typed interface/contract elaboration not yet lowered");
            require("end");
        };
        // The copied scanner can find a candidate, but cannot grant scope.
        // Only the actual root declaration parser confirms its byte origin.
        auto is_local_kind = [&]() {
            if (token_.kind != Kind::Identifier) return false;
            std::string name(token_.text);
            if (local_class_kinds.count(name)) return true;
            if (reserved(token_.text) || name.size() > 128) return false;
            Lexer scan = lexer_;
            Token next = scan.next();
            Token as = scan.next();
            if (next.kind != Kind::Identifier || as.kind != Kind::Identifier || as.text != "as") return false;
            Token previous = next;
            for (Token candidate = scan.next(); candidate.kind != Kind::End; candidate = scan.next()) {
                if (previous.kind == Kind::Identifier && previous.text == "define" &&
                        candidate.kind == Kind::Identifier && candidate.text == "keyword") {
                    Lexer look = scan;
                    Token declared = look.next();
                    Token as_token = look.next(), base = look.next(), end = look.next();
                    if (declared.kind == Kind::Identifier && declared.text == name &&
                            as_token.kind == Kind::Identifier && as_token.text == "as" &&
                            base.kind == Kind::Identifier && base.text == "class" &&
                            end.kind == Kind::Identifier && end.text == "end") {
                        if (local_class_kinds.size() >= 128)
                            fail("NATIVE_KIND_BUDGET: at most 128 local descriptors");
                        local_class_kinds.insert(name);
                        provisional_kinds.emplace(name, candidate.offset);
                        return true;
                    }
                }
                previous = candidate;
            }
            return false;
        };
        while (token_.text == "define" && peek_next().text == "keyword") {
            advance();
            parse_kind_descriptor();
        }
        if (!local_class_kinds.empty() &&
                (token_.text == "namespace" || token_.text == "use" ||
                 token_.text == "import" || token_.text == "export"))
            fail("NATIVE_KIND_SCOPE_UNSUPPORTED: descriptors are file-local without imports or exports");

        // A namespace is a file-header declaration, not an import or module
        // wrapper. Parse it before any import/export; never let the imported
        // dependency graph silently turn a late header into a valid header.
        if (token_.text == "use" && peek_next().text == "namespace")
            advance();
        if (accept("namespace")) {
            // The canonical core/types name is contextual in this header only.
            if (token_.kind == Kind::Identifier && accept("types")) program.namespace_name = "types";
            else program.namespace_name = identifier();
            require(";");
        }
        while (token_.text == "import" || token_.text == "export") {
            if (token_.text == "export") { export_declaration(program); continue; }
            advance();
            if (token_.text == "pkg") {
                // Recognize the canonical syntax without granting an
                // unverified package access to file-import authority.
                advance();
                if (token_.kind != Kind::String)
                    fail("package namespace import requires a quoted package identity");
                const std::string package_id(token_.text);
                if (package_id.empty() || package_id.size() > 4096 ||
                        package_id.find("..") != std::string::npos ||
                        package_id.back() == '.' ||
                        package_id.find('\\') != std::string::npos)
                    fail("invalid package namespace import identity");
                advance();
                if (accept("as")) {
                    (void)identifier();
                } else {
                    const std::string inferred = package_id.substr(package_id.rfind('.') + 1);
                    if (inferred.empty() ||
                            !((inferred.front() >= 'a' && inferred.front() <= 'z') ||
                              (inferred.front() >= 'A' && inferred.front() <= 'Z') ||
                              inferred.front() == '_') ||
                            !std::all_of(inferred.begin(), inferred.end(), [](unsigned char ch) {
                                return (ch >= 'a' && ch <= 'z') ||
                                       (ch >= 'A' && ch <= 'Z') ||
                                       (ch >= '0' && ch <= '9') || ch == '_';
                            }))
                        fail("package namespace import requires explicit as alias");
                }
                require(";");
                fail("package namespace imports require a verified package-export linker");
            }
            // Outside the host-only verified-metadata mode, namespace imports stay
            // fail-closed here; in that mode they are parsed into metadata and
            // still rejected for compilation below.
            if (token_.text == "namespace" && !verified_namespace_metadata_only_)
                fail("NAMESPACE_RUNTIME_BACKEND_UNSUPPORTED: native import namespace requires a verified "
                     "manifest package index and per-provider linker");
            if (token_.text == "contract")
                fail("native contract imports require a validated cross-unit linker");
            if (accept("namespace")) {
                // Parse namespace syntax into a separate AST family. A source
                // spelling must never be interpreted as an existing module
                // path or package-owner proof by the old module loader.
                NamespaceImportSyntax selected;
                selected.offset = token_.offset;
                selected.namespace_name = identifier();
                selected.local_name = accept("as")
                    ? identifier() : selected.namespace_name;
                if (!module_names_.insert(selected.local_name).second)
                    fail("duplicate imported namespace binding '" + selected.local_name + "'");
                require("from");
                if (token_.kind != Kind::String)
                    fail("native namespace import requires a quoted package selector");
                selected.package_selector = std::string(token_.text);
                if (selected.package_selector.empty()
                        || selected.package_selector.size() > 128)
                    fail("native namespace package selector exceeds 128 bytes");
                const auto& selector = selected.package_selector;
                if (selector != "+/") {
                    if (!((selector.front() >= 'A' && selector.front() <= 'Z')
                            || (selector.front() >= 'a' && selector.front() <= 'z')))
                        fail("invalid native namespace package alias");
                    for (unsigned char ch : selector)
                        if (!((ch >= 'A' && ch <= 'Z')
                                || (ch >= 'a' && ch <= 'z')
                                || (ch >= '0' && ch <= '9')
                                || ch == '_' || ch == '-'))
                            fail("invalid native namespace package alias");
                }
                advance();
                require(";");
                program.namespace_imports.push_back(std::move(selected));
                if (program.namespace_imports.size() > 32)
                    fail("native namespace import limit exceeded (32)");
                continue;
            }
            if (accept("fnc")) {
                // Java-compatible named function import: `import fnc a, b from "p";`
                // or `import fnc a as b from "p";`. One import record per name;
                // the module loader binds each to the target file's pub function.
                std::vector<ModuleImport> selected;
                const std::size_t offset = token_.offset;
                do {
                    ModuleImport imported;
                    imported.offset = offset;
                    imported.selected_function = true;
                    imported.selected_module = identifier();
                    imported.local_name = imported.selected_module;
                    selected.push_back(std::move(imported));
                } while (accept(","));
                if (accept("as")) {
                    if (selected.size() != 1) fail("named import aliases require exactly one selected name");
                    selected.front().local_name = identifier();
                }
                require("from");
                if (token_.kind != Kind::String) fail("native function import requires a quoted source path");
                const std::string path(token_.text);
                if (path.empty() || path.size() > 4096) fail("native import path must contain 1..4096 bytes");
                for (unsigned char ch : path)
                    if (ch < 32 || ch == 127 || ch == '\\')
                        fail("native import path escapes/control characters unsupported");
                advance();
                require(";");
                for (auto& imported : selected) {
                    if (module_names_.count(imported.local_name) || !function_import_names_.insert(imported.local_name).second)
                        fail("duplicate imported function binding '" + imported.local_name + "'");
                    imported.path = path;
                    program.imports.push_back(std::move(imported));
                }
                continue;
            }
            ModuleImport imported;
            imported.offset = token_.offset;
            imported.selected_class = accept("class");
            if (!imported.selected_class) require("module");
            imported.selected_module = identifier();
            imported.local_name = accept("as") ? identifier() : imported.selected_module;
            if (types::protected_core_identity(imported.local_name))
                fail("E_PRELUDE_SPOOF: module import alias cannot replace compiler-owned core identity");
            if (!module_names_.insert(imported.local_name).second)
                fail("duplicate imported module binding '" + imported.local_name + "'");
            require("from");
            if (accept("pkg")) {
                if (token_.kind != Kind::String)
                    fail("package module import requires a quoted package identity");
                // Module selectors and namespace imports share verified
                // package identity, never a fallback to a source filename.
                advance();
                require(";");
                fail("package namespace imports require a verified package-export linker");
            }
            if (token_.kind != Kind::String) fail("native module import requires a quoted source path");
            imported.path = std::string(token_.text);
            if (imported.path.empty() || imported.path.size() > 4096)
                fail("native import path must contain 1..4096 bytes");
            if (reserved_unsafe_stdlib_import(imported.path))
                fail("native unsafe standard-library import unavailable in guest domains");
            for (unsigned char ch : imported.path)
                if (ch < 32 || ch == 127 || ch == '\\')
                    fail("native import path escapes/control characters unsupported");
            advance();
            require(";");
            program.imports.push_back(std::move(imported));
        }
        if (token_.text == "namespace" ||
            (token_.text == "use" && peek_next().text == "namespace")) {
            if (!program.namespace_name.empty())
                fail("NAMESPACE_DUPLICATE: only one file-level namespace header is permitted");
            fail("NAMESPACE_HEADER_ORDER: namespace header must precede imports and declarations");
        }
        bool wrapped_module = false;
        if (token_.text == "import")
            fail("native contract imports require a validated cross-unit linker");
        // An external mtd receive/init is an actor runtime-only entrypoint,
        // not a free function, class method or native host export. Native
        // declaration linker / actor-state MIR must verify its source unit
        // before any LLVM IR is emitted. Explicit denial keeps parity tests
        // honest until that implementation exists.
        if (token_.text == "external" && peek_next().text == "mtd")
            fail("DECLARED_ACTOR_CODEGEN_UNSUPPORTED: external runtime-only "
                 "actor entrypoint needs manifest-verified receiver, state "
                 "loan and mailbox MIR");
        while (token_.text == "define" &&
                (peek_next().text == "dimension" || peek_next().text == "unit"))
            quantity_declaration();
        if (at_refined_quantity_alias() || at_protocol_declaration()) {
            if (!program.namespace_name.empty() || !program.imports.empty()
                    || !program.namespace_imports.empty() || !program.exports.empty())
                fail("E_REFINEMENT_SCOPE: Verified Core requires a standalone source file");
            parse_verified_functions(program, protocol_actor_library);
            return program;
        }
        if (protocol_actor_library)
            fail("E_PROTOCOL_ACTOR: host protocol artifact requires a verified protocol actor");
        while (token_.text == "export" || token_.text == "define" || token_.text == "declare" ||
               at_bare_type_alias() || at_denotation() ||
                (token_.text == "pub" &&
                 (peek_next().text == "define" || peek_next().text == "declare"))) {
            if (token_.text == "export") {
                export_declaration(program);
                continue;
            }
            if (at_type_only_introducer()) {
                type_only_declaration(program);
                continue;
            }
            if (at_denotation()) {
                type_denotation(program);
                continue;
            }
            if (at_bare_type_alias()) {
                bare_type_alias(program);
                continue;
            }
            // Unlike complete defined actors, declaration-only actors require
            // manifest-proven cross-file method/state linkage before any LLVM
            // IR may be emitted. Do not disguise them as empty actor classes.
            if (token_.text == "declare"
                    || (token_.text == "pub" && peek_next().text == "declare")) {
                fail("DECLARED_ACTOR_CODEGEN_UNSUPPORTED: native actor receiver, "
                     "sealed state and mailbox lowering require a verified "
                     "same-manifest namespace source set");
            }
            bool exported = accept("pub");
            require("define");
            if (token_.text == "sealed" || token_.text == "final")
                fail("native sealed/final/permits hierarchy unsupported");
            if (token_.text == "abstract")
                fail("NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native private abstract method slots unsupported: general class inheritance, originating-declaration virtual dispatch and trusted actor-hook lowering required; no IR may be emitted");
            if (accept("pub")) {
                if (exported) fail("duplicate pub modifier");
                exported = true;
            }
            if (accept("inverted")) {
                if (accept("struct")) {
                    program.inverted_structs.push_back(inverted_struct_declaration(exported));
                    continue;
                }
                if (accept("class"))
                    fail("DOP_INVERTED_CLASS_UNSUPPORTED: generation-checked row identities and method lowering required");
                fail("DOP_INVERTED_DECLARATION_UNSUPPORTED: expected struct or class");
            }
            if (token_.text == "macro") {
                if (exported) fail("NATIVE_MACRO_EXPANDER_REQUIRED: public macro export needs checked module visibility before LLVM IR; runtime fallback is forbidden");
                advance();
                macro_declaration();
                continue;
            }
            if (token_.text == "singleton")
                fail("ORES-SINGLETON-UNSUPPORTED: native singleton declarations require exactly-once complete publication, cycle/failure semantics, runtime-derived actor authority for shared state, and five-backend guest execution parity");
            // Java M0 admits compiler-only durable declarations. LLVM has no
            // typed history state, command-manifest or replay ABI yet.
            if (token_.text == "activity" || token_.text == "workflow")
                fail("DURABLE_M0_BACKEND_UNSUPPORTED: LLVM requires typed durable manifest and replay lowering");
            if (token_.text == "mtd") {
                parse_receiver_mtd(program, exported);
                continue;
            }
            if (token_.text == "type" || token_.text == "trait" ||
                    token_.text == "interface") {
                type_only_declaration(program, true, exported);
                continue;
            }
            // Never lower a GPU actor through the ordinary CPU actor parser.
            reject_unlowered_gpu_actor();
            if (token_.text == "state" && peek_next().text == "container")
                fail("STATE_CONTAINER_BACKEND_UNSUPPORTED: protected heap region and critical guard lowering required");
            if (token_.text == "virtual" && peek_next().text == "actor")
                fail("VIRTUAL_ACTOR_BACKEND_UNSUPPORTED: logical key and activation fencing required");
            if (token_.text == "supervisor")
                fail("NATIVE_SUPERVISOR_UNSUPPORTED: source supervisor requires immutable typed Failure and compiler-owned CONTROL lowering");
            if (token_.text == "model")
                fail("MODEL_BACKEND_UNSUPPORTED: native model graph requires verified operation provenance, configuration and codegen parity");
            if (accept("enum")) {
                if (token_.text != "MaxActorThreads")
                    fail("native user-defined tagged enum requires ADT layout and constructor lowering; expected 'MaxActorThreads'");
                if (exported) fail("built-in MaxActorThreads enum cannot be public in the native subset");
                built_in_actor_threads_enum();
                continue;
            }
            if (accept("contract")) {
                program.contracts.push_back(contract());
                continue;
            }
            if (accept("abstract"))
                fail("NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native private abstract method slots unsupported: native abstract declarations require inherited virtual-slot and override proof; no IR emitted");
            // HTTP transport actors are not generic mailbox actors. A
            // negative compiler result is required until request/message
            // lifetime admission and physical carrier shutdown are lowered.
            if ((token_.text == "http" && peek_next().text == "actor") ||
                (token_.text == "serial" && peek_next().text == "http"))
                fail("HTTP_ACTOR_BACKEND_UNSUPPORTED: native HTTP actor requires bounded request/message admission and physical shutdown lowering");
            if (token_.text == "keyword") {
                if (exported) fail("NATIVE_KIND_SCOPE_UNSUPPORTED: public descriptors require verified linker");
                parse_kind_descriptor();
                continue;
            }
            if (is_local_kind()) {
                advance();
                auto cls = class_declaration();
                cls.exported = exported;
                remember_class_scalar_fields(cls);
                program.classes.push_back(std::move(cls));
                break;
            }
            // define [pub] fnc/routine is not a module wrapper.
            if (token_.text == "fnc" || token_.text == "routine") {
                program.functions.push_back(function({}, exported));
                continue;
            }
            if (exported && token_.text != "class") fail("native public module wrapper is not supported in the i64 subset");
            if (accept("serial")) {
                require("actor");
                fail("native serial actor requires shared HTTP/message lane lowering");
            }
            if (accept("module")) {
                if (!local_class_kinds.empty())
                    fail("NATIVE_KIND_SCOPE_UNSUPPORTED: custom declaration descriptors do not enter modules");
                if (!defined_type_aliases_.empty() || !forwards_.empty())
                    fail("native module wrapper cannot import file-root forward aliases");
                program.module = identifier();
                if (accept("conforms")) {
                    do program.conforms.push_back(identifier()); while (accept(","));
                }
                accept("as");
                wrapped_module = true;
            } else {
                if (accept("class")) { auto cls = class_declaration(); cls.exported = exported; remember_class_scalar_fields(cls); program.classes.push_back(std::move(cls)); }
                else if (accept("actor")) program.actors.push_back(actor_declaration());
                else if (accept_transform_pipe_modifier()) {
                    require("actor");
                    fail("native transform-pipe actor requires typed pipeline role and transport lowering");
                } else fail("expected 'module', 'class' or 'actor'");
            }
            break;
        }
        while (token_.kind != Kind::End
                && !(wrapped_module && token_.text == "end")) {
            if (token_.text == "export") {
                // File-level export metadata must not be minted inside a
                // module wrapper and treated as a root symbol capability.
                if (wrapped_module) fail("EXPORT_SCOPE: file-level export inside module");
                export_declaration(program);
                continue;
            }
            if (program.inverted_main)
                fail("production inverted main must be the only source callable");
            if (!program.inverted_structs.empty() && looks_like_inverted_main()) {
                if (program.inverted_structs.size() != 1 || wrapped_module ||
                        !program.functions.empty() || !program.classes.empty() ||
                        !program.actors.empty() || !program.generators.empty())
                    fail("production inverted i64 requires one standalone schema and main");
                program.inverted_main = inverted_source_main(program.inverted_structs.front());
                continue;
            }
            if (token_.text == "import")
                fail("native contract imports require a validated cross-unit linker");
            if (at_denotation()) {
                type_denotation(program);
                continue;
            }
            if (at_bare_type_alias()) {
                bare_type_alias(program);
                continue;
            }
            if (at_type_only_introducer()) {
                type_only_declaration(program);
                continue;
            }
            if ((token_.text == "pub" && peek_next().text == "gpu") ||
                    (token_.text == "gpu" && peek_next().text == "fnc")) {
                gpu_kernel_source_declaration();
                continue;
            }
            if (token_.text == "gen" || token_.text == "generator" ||
                    (token_.text == "pub" &&
                     (peek_next().text == "gen" || peek_next().text == "generator"))) {
                if (program.generators.size() >= 512)
                    fail("native generator declaration limit exceeded (512)");
                auto generator = scalar_generator();
                for (const auto& prior : program.generators)
                    if (prior.name == generator.name)
                        throw std::runtime_error(
                            "duplicate native generator name/arity '" + generator.name +
                            "' at byte " + std::to_string(generator.offset));
                program.generators.push_back(std::move(generator));
                continue;
            }
            if (token_.kind == Kind::Identifier && accept("impl")) {
                const auto owner = identifier();
                require("as");
                do {
                    const bool visible = accept("pub");
                    require("mtd");
                    parse_owned_method(program, visible, owner, false);
                } while (!accept("end"));
                continue;
            }
            // A receiver-first mtd is a declaration, not a standalone function.
            // Preserve the previous define mtd name on Alias form separately.
            if (token_.text == "mtd" ||
                    (token_.text == "pub" && peek_next().text == "mtd")) {
                const bool method_exported = accept("pub");
                parse_receiver_mtd(program, method_exported);
                continue;
            }
            bool public_class = token_.text == "pub" && peek_next().text == "define";
            if (public_class) advance();
            if (accept("@")) {
                if (accept("CExportU32")) {
                    // Deliberately one exact host ABI slot; extending to
                    // parameters, pointers, uint64 or other host symbols
                    // requires a separate typed ownership and calling
                    // convention lowering contract.
                    require("(");
                    if (token_.kind != Kind::String)
                        fail("C_EXPORT_U32_REJECT: required literal C symbol");
                    const std::string c_symbol(token_.text);
                    advance();
                    require(")");
                    if (c_symbol != "ores_browser_abi_version")
                        fail("C_EXPORT_U32_REJECT: unsupported C symbol");
                    if (!program.module.empty() || !program.namespace_name.empty())
                        fail("C_EXPORT_U32_REJECT: module and namespace exports unsupported");
                    Function fn = function();
                    if (!fn.exported || fn.async_source_i64 ||
                        !fn.method_owner.empty() || !fn.parameters.empty() ||
                        !fn.generic_parameters.empty() ||
                        fn.returns_void || fn.return_type != ScalarType::I64 ||
                        !fn.pending_return_type_alias.empty() ||
                        !fn.return_class.empty() || !fn.return_sum.empty() ||
                        fn.has_declared_effects || !fn.result ||
                        fn.result->kind != Expression::Kind::Integer ||
                        fn.result->integer != 1 ||
                        !fn.locals.empty() || !fn.statements.empty() ||
                        !fn.early_returns.empty() || !fn.actor_spawns.empty() ||
                        !fn.actor_sends.empty() || !fn.actor_stops.empty() ||
                        !fn.actor_actions.empty() || !fn.actor_field_writes.empty() ||
                        !fn.ready_await_actor.empty() || !fn.done_await_actor.empty() ||
                        !fn.ready_future_name.empty() || !fn.ready_future_actor.empty() ||
                        !fn.source_tasks.empty() ||
                        !fn.future_pipelines.empty() || fn.scalar_while ||
                        fn.caught_throw_value || !fn.caught_throw_defers.empty())
                        fail("C_EXPORT_U32_REJECT: initial browser version export must be literal int 1 without effects");
                    if (fn.name == c_symbol || fn.name == "main")
                        fail("C_EXPORT_U32_REJECT: guest symbol collides with C ABI");
                    for (const auto& prior : program.functions)
                        if (prior.c_export_u32_symbol == c_symbol ||
                            prior.name == c_symbol)
                            fail("C_EXPORT_U32_REJECT: duplicate or colliding C ABI symbol");
                    fn.c_export_u32_symbol = c_symbol;
                    program.functions.push_back(std::move(fn));
                    continue;
                }
                if (token_.text == "ActorFrameBudget" || token_.text == "ActorLifetimeFrameBudget") {
                    unsigned depth = 16, lifetime = 0;
                    bool depth_seen = false, lifetime_seen = false;
                    do {
                        const bool cumulative = accept("ActorLifetimeFrameBudget");
                        if (!cumulative) require("ActorFrameBudget");
                        bool& seen = cumulative ? lifetime_seen : depth_seen;
                        if (seen) fail("duplicate actor frame budget");
                        seen = true;
                        require("(");
                        const std::string literal(token_.text);
                        if (token_.kind != Kind::Integer || literal.empty() || literal.size() > 2 ||
                            !std::all_of(literal.begin(), literal.end(),
                                [](char c) { return c >= '0' && c <= '9'; }))
                            fail("actor frame budget requires a bounded decimal literal");
                        unsigned value = 0;
                        for (char digit : literal) value = value * 10 + (digit - '0');
                        if (cumulative && (!value || value > 64))
                            fail("@ActorLifetimeFrameBudget requires 1..64");
                        if (!cumulative && value > 16)
                            fail("@ActorFrameBudget exceeds native actor frame limit (16)");
                        (cumulative ? lifetime : depth) = value;
                        advance();
                        require(")");
                    } while (accept("@"));
                    require("define");
                    require("actor");
                    auto actor = actor_declaration();
                    actor.frame_budget = depth;
                    actor.lifetime_frame_budget = lifetime;
                    actor.explicit_frame_budget = true;
                    program.actors.push_back(std::move(actor));
                    continue;
                }
                const MaxActorThreads cap = actor_max_threads_attribute();
                require("define");
                require("actor");
                auto actor = actor_declaration();
                actor.max_actor_threads = cap;
                program.actors.push_back(std::move(actor));
            } else if (accept("define")) {
                if (token_.text == "sealed" || token_.text == "final")
                    fail("native sealed/final/permits hierarchy unsupported");
                if (token_.text == "abstract")
                    fail("NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native private abstract method slots unsupported: general class inheritance, originating-declaration virtual dispatch and trusted actor-hook lowering required; no IR may be emitted");
                if (accept("pub")) {
                    if (public_class) fail("duplicate pub modifier");
                    public_class = true;
                }
                if (accept("inverted")) {
                    if (accept("struct")) {
                        program.inverted_structs.push_back(inverted_struct_declaration(public_class));
                        continue;
                    }
                    if (accept("class"))
                        fail("DOP_INVERTED_CLASS_UNSUPPORTED: generation-checked row identities and method lowering required");
                    fail("DOP_INVERTED_DECLARATION_UNSUPPORTED: expected struct or class");
                }
                if (token_.text == "macro") {
                    fail("NATIVE_MACRO_EXPANDER_REQUIRED: define macro is compile-time-only; "
                         "native expansion must complete before LLVM IR and runtime fallback is forbidden");
                }
                if (token_.text == "singleton")
                    fail("ORES-SINGLETON-UNSUPPORTED: native singleton declarations require exactly-once complete publication, cycle/failure semantics, runtime-derived actor authority for shared state, and five-backend guest execution parity");
                // Java M0 admits compiler-only durable declarations. LLVM has no
                // typed history state, command-manifest or replay ABI yet.
                if (token_.text == "activity" || token_.text == "workflow")
                    fail("DURABLE_M0_BACKEND_UNSUPPORTED: LLVM requires typed durable manifest and replay lowering");
                if (token_.text == "mtd") {
                    parse_receiver_mtd(program, public_class);
                    continue;
                }
                if (token_.text == "type" || token_.text == "trait" ||
                        token_.text == "interface") {
                    type_only_declaration(program, true, public_class);
                    continue;
                }
                // Never lower a GPU actor through the ordinary CPU actor parser.
                reject_unlowered_gpu_actor();
                if (token_.text == "state" && peek_next().text == "container")
                    fail("STATE_CONTAINER_BACKEND_UNSUPPORTED: protected heap region and critical guard lowering required");
                if (token_.text == "virtual" && peek_next().text == "actor")
                    fail("VIRTUAL_ACTOR_BACKEND_UNSUPPORTED: logical key and activation fencing required");
                if (token_.text == "supervisor")
                    fail("NATIVE_SUPERVISOR_UNSUPPORTED: source supervisor requires immutable typed Failure and compiler-owned CONTROL lowering");
                if (token_.text == "model")
                    fail("MODEL_BACKEND_UNSUPPORTED: native model graph requires verified operation provenance, configuration and codegen parity");
                if (accept("abstract"))
                    fail("NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native private abstract method slots unsupported: native abstract declarations require inherited virtual-slot and override proof; no IR emitted");
                // Keep the same fail-closed HTTP actor gate inside modules,
                // including pub/define and define/pub visibility order.
                if ((token_.text == "http" && peek_next().text == "actor") ||
                    (token_.text == "serial" && peek_next().text == "http"))
                    fail("HTTP_ACTOR_BACKEND_UNSUPPORTED: native HTTP actor requires bounded request/message admission and physical shutdown lowering");
                if (token_.text == "keyword") {
                    if (wrapped_module || public_class)
                        fail("NATIVE_KIND_SCOPE_UNSUPPORTED: descriptor requires private file root");
                    parse_kind_descriptor();
                    continue;
                }
                if (is_local_kind()) {
                    if (wrapped_module)
                        fail("NATIVE_KIND_SCOPE_UNSUPPORTED: custom declaration descriptors do not enter modules");
                    advance();
                    auto cls = class_declaration();
                    cls.exported = public_class;
                    remember_class_scalar_fields(cls);
                    program.classes.push_back(std::move(cls));
                    continue;
                }
                if (token_.text == "fnc" || token_.text == "routine" || scalar_return_prefix_ahead()) {
                    program.functions.push_back(function({}, public_class));
                    continue;
                }
                if (public_class && token_.text != "class") fail("native pub define currently supports only class declarations");
                if (accept("serial")) {
                    require("actor");
                    fail("native serial actor requires shared HTTP/message lane lowering");
                }
                if (accept("enum")) {
                    if (token_.text != "MaxActorThreads")
                        fail("native user-defined tagged enum requires ADT layout and constructor lowering; expected 'MaxActorThreads'");
                    built_in_actor_threads_enum();
                }
                else if (accept("class")) { auto cls = class_declaration(); cls.exported = public_class; remember_class_scalar_fields(cls); program.classes.push_back(std::move(cls)); }
                else if (accept("actor")) program.actors.push_back(actor_declaration());
                else if (accept_transform_pipe_modifier()) {
                    require("actor");
                    fail("native transform-pipe actor requires typed pipeline role and transport lowering");
                } else fail("expected 'class' or 'actor'");
            } else if (token_.text == "import") {
                fail("native module imports unsupported until typed module/linker lowering");
            } else if (token_.text == "suspend") {
                program.cooperative_loops.push_back(cooperative_scalar_loop());
            } else if (macro_invocation_ahead()) {
                fail("NATIVE_MACRO_EXPANDER_REQUIRED: macro invocation is compile-time syntax; "
                     "native expansion must complete before LLVM IR and runtime fallback is forbidden");
            } else {
                program.functions.push_back(function());
            }
        }
        for (auto& method : methods_) program.functions.push_back(std::move(method));
        if (!value_arm_helpers_.empty()) {
            // This first profile is standalone and scalar-only. No package,
            // actor or externally visible closure ABI can be manufactured.
            if (wrapped_module || !program.module.empty() || !program.namespace_name.empty() ||
                !program.imports.empty() || !program.namespace_imports.empty() ||
                !program.exports.empty() || !program.classes.empty() || !program.actors.empty())
                fail("NATIVE_VALUE_ARM_SCOPE_UNSUPPORTED: standalone scalar compilation unit required");
            for (auto& helper : value_arm_helpers_)
                program.functions.push_back(std::move(helper));
        }
        if (!tuple_pattern_helpers_.empty()) {
            // This first profile is standalone and scalar-only. No package,
            // actor or externally visible closure ABI can be manufactured.
            if (wrapped_module || !program.module.empty() || !program.namespace_name.empty() ||
                !program.imports.empty() || !program.namespace_imports.empty() ||
                !program.exports.empty() || !program.classes.empty() || !program.actors.empty())
                fail("NATIVE_TUPLE_PATTERN_SCOPE_UNSUPPORTED: standalone scalar compilation unit required");
            for (auto& helper : tuple_pattern_helpers_)
                program.functions.push_back(std::move(helper));
        }
        if (!leading_scalar_helpers_.empty()) {
            if (wrapped_module || !program.module.empty() || !program.namespace_name.empty() ||
                !program.imports.empty() || !program.namespace_imports.empty() ||
                !program.exports.empty() || !program.classes.empty() || !program.actors.empty() ||
                !program.generators.empty() || program.functions.size() != 1 ||
                program.functions.front().name != "main")
                fail("NATIVE_LEADING_LAMBDA_SCOPE: standalone scalar main required");
            for (auto& helper : leading_scalar_helpers_)
                program.functions.push_back(std::move(helper));
        }
        if (!closed_nullary_helpers_.empty()) {
            if (wrapped_module || !program.module.empty() || !program.namespace_name.empty() ||
                !program.imports.empty() || !program.namespace_imports.empty() ||
                !program.exports.empty() || !program.classes.empty() || !program.actors.empty())
                fail("NATIVE_CLOSED_LAMBDA_PROFILE: standalone scalar compilation unit required");
            for (auto& helper : closed_nullary_helpers_)
                program.functions.push_back(std::move(helper));
        }
        if (wrapped_module) require("end");
        validate_actor_forwards(program);
        if (token_.kind != Kind::End) fail("unexpected trailing source");
        resolve_scalar_generator_delegation(program);
        // The package-local host graph is not connected to an authenticated
        // v2 manifest/source loader and native codegen yet. Namespace AST
        // imports must not silently enter the existing relative module linker.
        if (!verified_namespace_metadata_only_ && !program.namespace_imports.empty())
            fail("NAMESPACE_RUNTIME_BACKEND_UNSUPPORTED: native namespace imports require verified v2 package manifests and cross-unit lowering");
        validate_type_only_declarations(program);
        if (!verified_namespace_metadata_only_ && !program.namespace_name.empty() &&
                (!program.functions.empty() || !program.classes.empty() ||
                 !program.actors.empty() || !program.inverted_structs.empty() || !program.contracts.empty() ||
                 !program.cooperative_loops.empty() || !program.generators.empty())) {
            // First real native namespace execution slice: exactly one
            // standalone, pure, zero-arg scalar main returning checked literal arithmetic.
            // No imports, namespace cross-file linking, actors, closures or
            // source FFI can acquire identity/dispatch authority here.
            const bool checked_scalar_main = namespace_checked_scalar_main(program);
            // Only the existing explicit relative-file function linker may
            // consume this contextual core/types source identity. The
            // standalone parser and final resolver retain their existing gates.
            const bool linked_types = relative_import_unit_ &&
                program.namespace_name == "types" &&
                program.module.empty() && program.imports.empty() &&
                program.namespace_imports.empty() && program.exports.empty() &&
                program.classes.empty() && program.actors.empty() &&
                program.sum_types.empty() && program.contracts.empty() &&
                program.conforms.empty() && program.type_only_declarations.empty() &&
                program.type_constraint_descriptors.empty() &&
                program.inverted_structs.empty() && !program.inverted_main &&
                !program.pointer_int_plan && program.cooperative_loops.empty() &&
                program.generators.empty() && !program.functions.empty();
            if (!checked_scalar_main && !linked_types)
                fail("NAMESPACE_RUNTIME_BACKEND_UNSUPPORTED: only standalone checked literal-arithmetic i64 main is native-lowered; multi-file actor namespaces remain gated");
        }
        if (!provisional_kinds.empty())
            fail("NATIVE_KIND_FORWARD_NOT_ROOT: provisional descriptor was not confirmed at file root");
        if (!local_class_kinds.empty() && (!program.namespace_name.empty() || wrapped_module ||
                !program.imports.empty() || !program.namespace_imports.empty() || !program.exports.empty()))
            fail("NATIVE_KIND_SCOPE_UNSUPPORTED: descriptor requires unwrapped file root");
        compile_type_constraint_descriptors(program);
        lower_extension_calls(program);
        resolve_alias_uses(program);
        // Even an otherwise empty unit containing only a GPU kernel must
        // never be silently admitted as a host-only or empty native program.
        if (!gpu_kernel_source_signatures_.empty())
            throw std::runtime_error(
                "GPU-LAUNCH-008: GPU source declarations and signatures are "
                "checked, but device body lowering, host value types and "
                "completion fences are not executable; no implicit CPU fallback");
        if (program.functions.empty() && program.actors.empty() && program.classes.empty() &&
                program.cooperative_loops.empty() && program.generators.empty() &&
                program.type_only_declarations.empty() && program.inverted_structs.empty())
            fail("expected at least one function, generator, actor, type-only or inverted struct declaration");
        // P0 C host exposure is deliberately *version-only*. Without this
        // whole-source check a second unannotated guest function would retain
        // external LLVM linkage and become a callable ELF export, bypassing
        // the supposedly closed one-symbol browser ABI.
        for (const auto& fn : program.functions) {
            if (fn.c_export_u32_symbol.empty()) continue;
            if (program.functions.size() != 1 ||
                !program.actors.empty() || !program.classes.empty() ||
                !program.generators.empty() || !program.cooperative_loops.empty() ||
                !program.type_only_declarations.empty() ||
                !program.contracts.empty() || !program.imports.empty() ||
                !sum_types_.empty())
                fail("C_EXPORT_U32_REJECT: version-only host source may contain only one guest function and no other declarations");
        }
        if (!program.cooperative_loops.empty() &&
                (program.cooperative_loops.size() != 1 || !program.functions.empty() ||
                 !program.generators.empty() || !program.actors.empty() ||
                 !program.classes.empty() || !program.module.empty())) {
            fail("first AOT continuation slice requires exactly one standalone suspend function");
        }
        if (boolean_alias_used_ && (boolean_nominal_seen_ || program.module == "boolean" ||
                defined_type_aliases_.count("boolean") || forwards_.count("boolean") ||
                !program.imports.empty() || !program.namespace_imports.empty()))
            fail("E_TYPE_ALIAS_SHADOWED: boolean requires unambiguous standalone scalar type resolution");
        program.sum_types = std::move(sum_types_);
        return program;
    }

    static void validate_complete(const Program& program) { validate(program); }

private:
    std::unordered_set<std::string> inverted_struct_names_;

    // Structural lexer lookahead is only a dispatch hint, never authorization:
    // the full source is still consumed and checked below. Other functions
    // following an inverted declaration retain the legacy fail-closed path.
    bool looks_like_inverted_main() const {
        if (token_.text != "fnc") return false;
        Lexer probe = lexer_;
        for (std::size_t i = 0; i < 32; ++i) {
            const auto next = probe.next();
            if (next.kind == Kind::End || next.text == "}") return false;
            if (next.text == "InvertedArray") return true;
        }
        return false;
    }

    std::size_t inverted_source_index() {
        const auto n = signed_integer_literal();
        if (n < 0 || static_cast<std::uint64_t>(n) >
                         static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
            fail("production inverted row index must fit nonnegative size_t");
        return static_cast<std::size_t>(n);
    }

    InvertedScalarLiteral inverted_source_scalar(InvertedScalarKind expected) {
        InvertedScalarLiteral value;
        value.type = expected;
        switch (expected) {
            case InvertedScalarKind::I64: {
                const auto signed_value = signed_integer_literal();
                value.bits = static_cast<std::uint64_t>(signed_value);
                return value;
            }
            case InvertedScalarKind::Bool:
                if (accept("true")) value.bits = 1;
                else if (accept("false")) value.bits = 0;
                else fail("inverted bool payload requires true or false literal");
                return value;
            case InvertedScalarKind::F64: {
                // The first source ABI uses an explicit raw-bits constructor.
                // It preserves NaN payloads, signed zero, infinities and
                // subnormals without locale-dependent decimal conversion.
                require("f64_bits"); require("(");
                if (token_.kind != Kind::Integer)
                    fail("f64_bits requires one unsigned decimal u64 payload");
                std::string digits(token_.text);
                if (digits.empty() || digits.front() == '_' || digits.back() == '_' ||
                        digits.find("__") != std::string::npos)
                    fail("malformed f64_bits payload");
                digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
                const auto parsed = std::from_chars(
                    digits.data(), digits.data() + digits.size(), value.bits, 10);
                if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size())
                    fail("f64_bits payload exceeds unsigned 64-bit range");
                advance();
                require(")");
                return value;
            }
            default:
                fail("unsupported inverted scalar literal kind");
        }
    }

    InvertedSourceMain inverted_source_main(const InvertedStructDecl& decl) {
        if (decl.fields.empty() || decl.fields.size() > 64)
            fail("production inverted main requires 1..64 typed scalar fields");
        InvertedSourceMain result;
        result.schema_name = decl.name;
        require("fnc"); require("main"); require("("); require(")");
        require(":"); require("int"); require("{");
        require("let");
        result.owner_name = identifier();
        require("=");
        require("InvertedArray"); require("<");
        if (identifier() != decl.name)
            fail("production inverted collection nominal schema mismatch");
        require(">"); require("."); require("with_capacity"); require("(");
        result.capacity = inverted_source_index();
        if (result.capacity == 0 || result.capacity > 256)
            fail("production inverted capacity must be 1..256");
        require(")"); require(";");
        while (true) {
            if (token_.kind == Kind::End || result.operations.size() == 1024)
                fail("production inverted main missing return or operation budget exceeded");
            InvertedSourceOperation op;
            if (accept("return")) {
                if (identifier() != result.owner_name)
                    fail("production inverted return must read the local owner");
                require("."); require("get"); require("(");
                op.kind = InvertedSourceOperation::Kind::ReturnRead;
                op.index = inverted_source_index();
                require(",");
                op.field = identifier();
                require(")"); require(";");
                result.operations.push_back(std::move(op));
                require("}");
                return result;
            }
            if (identifier() != result.owner_name)
                fail("production inverted operation must target the local owner");
            require(".");
            if (accept("push")) {
                op.kind = InvertedSourceOperation::Kind::Push;
                require("(");
                op.typed_values.reserve(decl.fields.size());
                for (std::size_t field_index = 0; field_index < decl.fields.size(); ++field_index) {
                    if (field_index) require(",");
                    const auto literal = inverted_source_scalar(decl.fields[field_index].type);
                    op.typed_values.push_back(literal);
                    if (decl.fields.size() == 2 &&
                            decl.fields[0].type == InvertedScalarKind::I64 &&
                            decl.fields[1].type == InvertedScalarKind::I64) {
                        std::memcpy(&op.values[field_index], &literal.bits, sizeof(literal.bits));
                    }
                }
                require(")");
            } else if (accept("set")) {
                op.kind = InvertedSourceOperation::Kind::WriteField;
                require("("); op.index = inverted_source_index();
                require(","); op.field = identifier(); require(",");
                const auto field = std::find_if(decl.fields.begin(), decl.fields.end(),
                    [&](const InvertedStructField& candidate) {
                        return candidate.name == op.field;
                    });
                if (field == decl.fields.end())
                    fail("inverted set references unknown field");
                op.typed_value = inverted_source_scalar(field->type);
                if (field->type == InvertedScalarKind::I64) {
                    std::memcpy(&op.value, &op.typed_value->bits,
                                sizeof(op.typed_value->bits));
                }
                require(")");
            } else if (accept("erase_swap")) {
                op.kind = InvertedSourceOperation::Kind::EraseSwap;
                require("("); op.index = inverted_source_index(); require(")");
            } else {
                fail("production inverted supports only push, set, erase_swap and terminal get");
            }
            require(";");
            result.operations.push_back(std::move(op));
        }
    }

    InvertedStructDecl inverted_struct_declaration(bool exported) {
        InvertedStructDecl decl;
        decl.exported = exported;
        decl.offset = token_.offset;
        decl.name = identifier();
        if (decl.name == "boolean") boolean_nominal_seen_ = true;
        if (!inverted_struct_names_.insert(decl.name).second)
            fail("duplicate inverted struct declaration");
        require("as");
        std::unordered_set<std::string> members;
        while (token_.text != "end") {
            if (token_.kind == Kind::End)
                fail("unterminated inverted struct declaration");
            if (decl.fields.size() == 64)
                fail("inverted struct field limit exceeded (64)");
            InvertedStructField field;
            field.offset = token_.offset;
            field.mutable_field = accept("let");
            field.name = identifier();
            if (!members.insert(field.name).second)
                fail("duplicate inverted struct field");
            require(":");
            if (accept("int") || accept("i64"))
                field.type = InvertedScalarKind::I64;
            else if (accept("bool"))
                field.type = InvertedScalarKind::Bool;
            else if (accept("f64"))
                field.type = InvertedScalarKind::F64;
            else fail("inverted struct member requires fixed scalar int/i64, bool or f64; nested inverted, pointers and resources require checked layout lowering");
            require(";");
            decl.fields.push_back(std::move(field));
        }
        if (decl.fields.empty()) fail("empty inverted struct is not admitted");
        require("end");
        return decl;
    }
    std::vector<gpu::source_link::Signature> gpu_kernel_source_signatures_;
    std::vector<std::pair<std::string, gpu::body_hir::CheckedBody>> gpu_kernel_typed_body_hirs_;
    std::vector<NativeSumType> sum_types_;
    bool is_sum_name(const std::string& name) const {
        return name.rfind("Option<", 0) == 0 || name.rfind("Result<", 0) == 0;
    }
    static bool sum_variant(std::string_view name) { return name == "Some" || name == "None" || name == "Ok" || name == "Err"; }

    bool at_type_only_introducer() const {
        return token_.text == "declare" ||
               (token_.text == "pub" && peek_next().text == "declare");
    }

    // Java's legacy `type Name = Target;` (and `pub type ...`) is the same
    // transparent alias as `define type Name = Target;`.
    bool at_bare_type_alias() const {
        return (token_.text == "type" && peek_next().kind == Kind::Identifier) ||
               (token_.text == "pub" && peek_next().text == "type");
    }

    bool at_denotation() const {
        return token_.text == "denote" &&
            (peek_next().text == "type" || peek_next().text == "pub" ||
             peek_next().text == "private");
    }

    void type_denotation(Program& program) {
        require("denote");
        // The existing scalar catalog supports transparent scalar identities,
        // not package-linked visibility or scoped nominal/generic denotations.
        if (!program.namespace_name.empty() || !program.module.empty() ||
                !program.imports.empty() || !program.namespace_imports.empty())
            fail("TYPE_DENOTE_SCOPE_UNSUPPORTED: standalone file scope required");
        if (token_.text == "pub" || token_.text == "private")
            fail("TYPE_DENOTE_VISIBILITY_UNSUPPORTED: explicit visibility requires linked type metadata");
        if (token_.text != "type") fail("TYPE_DENOTE_KIND: expected type");
        type_only_declaration(program, true, false, true);
    }

    void bare_type_alias(Program& program) {
        const bool exported = accept("pub");
        if (token_.text != "type") fail("expected 'type'");
        type_only_declaration(program, true, exported);
    }

    // Aliases are compile-time spellings for the existing scalar ABI, never
    // new native structs. Resolve through a bounded chain; a missing target or
    // trait/interface name must fail instead of becoming a forged class.
    ScalarType resolve_scalar_alias(const std::string& name) const {
        std::unordered_set<std::string> seen;
        std::string current = name;
        for (std::size_t depth = 0; depth < 129; ++depth) {
            if (current == "int") return ScalarType::I64;
            if (current == "bool") return ScalarType::Bool;
            if (!seen.insert(current).second)
                throw std::runtime_error("TYPE_ALIAS_CYCLE: cyclic scalar alias '" + current + "'");
            auto alias = scalar_alias_targets_.find(current);
            if (alias == scalar_alias_targets_.end()) {
                if (type_only_nominals_.count(current))
                    throw std::runtime_error("TYPE_ALIAS_KIND_MISMATCH: alias '" + name
                                             + "' names a trait/interface '" + current + "'");
                throw std::runtime_error("TYPE_ALIAS_UNKNOWN_TARGET: alias '" + name
                                         + "' targets unknown scalar type '" + current + "'");
            }
            current = alias->second;
        }
        throw std::runtime_error("TYPE_ALIAS_DEPTH_BUDGET: maximum alias depth is 128");
    }

    std::string type_only_scalar(bool allow_void) {
        if (token_.text == "int" || token_.text == "bool" ||
                (allow_void && token_.text == "void")) {
            std::string type(token_.text);
            advance();
            return type;
        }
        // Type aliases are complete declarations. Canonicalize their
        // underlying scalar ABI only after whole-catalog validation.
        if (token_.kind == Kind::Identifier && !reserved(token_.text) &&
                scalar_alias_targets_.count(std::string(token_.text))) {
            return identifier();
        }
        fail("TYPE_ONLY_UNSUPPORTED_TYPE: native v1 admits only int/bool scalar"
             " signatures and void results; nominal/generic lowering is not verified");
    }

    std::string type_alias_target() {
        if (accept("int") || accept("i64")) return "int";
        if (accept("bool")) return "bool";
        if (token_.kind == Kind::Identifier && !reserved(token_.text))
            return identifier();
        fail("TYPE_ONLY_UNSUPPORTED_TYPE: alias target must name int/i64, bool or another alias");
    }

    std::int64_t constraint_i64() {
        const bool negative = accept("-");
        if (token_.kind != Kind::Integer)
            fail("CONSTRAINT_I64_REQUIRED: constraint operand must be signed i64");
        std::string digits(token_.text);
        if (digits.front() == '_' || digits.back() == '_' ||
                digits.find("__") != std::string::npos)
            fail("CONSTRAINT_I64_MALFORMED: malformed integer separator");
        digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
        std::uint64_t magnitude = 0;
        const auto parsed = std::from_chars(
            digits.data(), digits.data() + digits.size(), magnitude);
        const std::uint64_t negative_limit = (std::uint64_t{1} << 63);
        const std::uint64_t positive_limit =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        const std::uint64_t limit = negative ? negative_limit : positive_limit;
        if (parsed.ec != std::errc{} ||
                parsed.ptr != digits.data() + digits.size() ||
                magnitude > limit)
            fail("CONSTRAINT_I64_OVERFLOW: constraint operand exceeds signed i64");
        advance();
        if (!negative) return static_cast<std::int64_t>(magnitude);
        if (magnitude == negative_limit)
            return std::numeric_limits<std::int64_t>::min();
        return -static_cast<std::int64_t>(magnitude);
    }

    void type_alias_constraints(TypeOnlyDecl& decl) {
        if (!accept("with")) return;
        if (decl.alias_target != "int")
            fail("CONSTRAINT_REPRESENTATION_UNSUPPORTED: descriptor v1 requires direct int/i64 alias");

        bool have_min = false;
        bool have_max = false;
        std::int64_t minimum = 0;
        std::int64_t maximum = 0;
        for (;;) {
            if (accept("min")) {
                if (have_min) fail("CONSTRAINT_DUPLICATE_MIN");
                minimum = constraint_i64();
                have_min = true;
            } else if (accept("max")) {
                if (have_max) fail("CONSTRAINT_DUPLICATE_MAX");
                maximum = constraint_i64();
                have_max = true;
            } else {
                fail("CONSTRAINT_PREDICATE_UNSUPPORTED: with admits min/max inclusive i64 only");
            }
            if (!accept("and")) break;
            if (token_.text == ";")
                fail("CONSTRAINT_PREDICATE_REQUIRED: expected constraint after and");
        }
        if (have_min && have_max && minimum > maximum)
            fail("CONSTRAINT_EMPTY_RANGE: min exceeds max");

        if (have_min) {
            TypeOnlyDecl::Constraint constraint;
            constraint.kind = TypeOnlyDecl::Constraint::Kind::MinInclusive;
            constraint.value = minimum;
            decl.constraints.push_back(constraint);
        }
        if (have_max) {
            TypeOnlyDecl::Constraint constraint;
            constraint.kind = TypeOnlyDecl::Constraint::Kind::MaxInclusive;
            constraint.value = maximum;
            decl.constraints.push_back(constraint);
        }
    }

    static std::string sha256_hex(const std::string& canonical) {
        llvm::SHA256 hash;
        hash.update(llvm::StringRef(canonical));
        const auto digest = hash.final();
        static constexpr char digits[] = "0123456789abcdef";
        std::string result;
        result.reserve(digest.size() * 2);
        for (std::uint8_t value : digest) {
            result.push_back(digits[(value >> 4) & 0x0f]);
            result.push_back(digits[value & 0x0f]);
        }
        return result;
    }

    void compile_type_constraint_descriptors(Program& program) const {
        program.type_constraint_descriptors.clear();
        for (const auto& decl : program.type_only_declarations) {
            if (decl.kind != TypeOnlyDecl::Kind::Alias || decl.constraints.empty())
                continue;
            TypeConstraintDescriptor descriptor;
            descriptor.schema_id = "ores.type-constraint.v1";
            descriptor.representation = "i64";
            const std::string local_name = decl.module_name.empty()
                ? decl.name : decl.module_name + "." + decl.name;
            descriptor.qualified_type_name = program.namespace_name.empty()
                ? local_name : program.namespace_name + "." + local_name;
            descriptor.canonical = descriptor.schema_id +
                "|type=" + descriptor.qualified_type_name + "|repr=i64";
            for (const auto& constraint : decl.constraints) {
                if (constraint.kind == TypeOnlyDecl::Constraint::Kind::MinInclusive) {
                    descriptor.canonical += "|min_inclusive_i64=" +
                        std::to_string(constraint.value) +
                        "|error=ORES_CONSTRAINT_MIN_INCLUSIVE_I64";
                } else {
                    descriptor.canonical += "|max_inclusive_i64=" +
                        std::to_string(constraint.value) +
                        "|error=ORES_CONSTRAINT_MAX_INCLUSIVE_I64";
                }
            }
            descriptor.fingerprint = sha256_hex(descriptor.canonical);
            program.type_constraint_descriptors.push_back(std::move(descriptor));
        }
    }

    void type_only_declaration(Program& program, bool already_defined = false,
                               bool before_public = false, bool denotation = false) {
        bool exported = before_public;
        if (already_defined) {
            if (accept("pub")) {
                if (exported) fail("TYPE_ONLY_DUPLICATE_VISIBILITY: duplicate pub");
                exported = true;
            }
        } else {
            const bool prefix_public = accept("pub");
            require("declare");
            const bool postfix_public = accept("pub");
            if ((prefix_public && postfix_public) || token_.text == "pub")
                fail("TYPE_ONLY_DUPLICATE_VISIBILITY: duplicate pub");
            exported = prefix_public || postfix_public;
        }

        // A declared actor is only a same-source compile-time identity. It
        // must resolve to exactly one real native actor, and never creates
        // mailbox storage, a runtime actor or a foreign type capability.
        // Exported forward signatures cannot be enforced by this native actor
        // ABI, which has no actor visibility field, so reject them for now.
        if (!already_defined && accept("actor")) {
            // Under a namespace header an exported declaration is a
            // manifest-level (cross-file) declared actor, owned by the
            // declared-actor codegen gate rather than the same-source forward.
            if (exported && !program.namespace_name.empty())
                fail("DECLARED_ACTOR_CODEGEN_UNSUPPORTED: native actor receiver, "
                     "sealed state and mailbox lowering require a verified "
                     "same-manifest namespace source set");
            if (exported)
                fail("NATIVE_ACTOR_FORWARD_PUBLIC_UNSUPPORTED: native actor forward visibility needs an actor export ABI");
            const std::string name = nominal_declaration_name();
            if (token_.text == "<")
                fail("NATIVE_ACTOR_FORWARD_GENERIC_UNSUPPORTED: native actor generics require typed specialization");
            // As on Java, a forward declaration never carries a body; the
            // actor's state and handlers belong to its 'define actor'.
            if (token_.text == "as")
                fail("NATIVE_ACTOR_FORWARD_BODY: actor forward declaration cannot supply a body");
            require(";");
            if (!actor_forwards_.emplace(name, program.module).second)
                fail("NATIVE_ACTOR_FORWARD_DUPLICATE: duplicate actor forward '" + name + "'");
            return;
        }
        if (!already_defined && token_.text == "isoactor")
            fail("NATIVE_ACTOR_FORWARD_KIND_UNSUPPORTED: private isoactor needs isolated actor heap/lifecycle lowering");

        TypeOnlyDecl decl;
        decl.module_name = program.module;
        decl.exported = exported;
        // Java TransparentTypeAliasTest: `define type alias Name as Target;` is
        // the canonical spelling; `type Name = Target;` and `define type Name =
        // Target;` are the same transparent alias. `declare` keeps only `=`.
        bool alias_as_spelling = false;
        if (accept("type")) {
            decl.kind = TypeOnlyDecl::Kind::Alias;
            if (!denotation && already_defined && token_.text == "alias" &&
                    peek_next().kind == Kind::Identifier) {
                advance();
                alias_as_spelling = true;
            }
        }
        else if (accept("trait")) decl.kind = TypeOnlyDecl::Kind::Trait;
        else if (accept("interface")) decl.kind = TypeOnlyDecl::Kind::Interface;
        else fail("TYPE_ONLY_INVALID_KIND: declare admits type, trait or interface; "
                  "define model is a runtime type and value");

        decl.name = identifier();
        if (decl.name == "boolean") boolean_nominal_seen_ = true;
        if (types::protected_core_identity(decl.name))
            fail("E_PRELUDE_SPOOF: type/trait declaration cannot replace compiler-owned core identity");
        if (native_ownership_intrinsic_name(decl.name))
            fail("NATIVE_OWNERSHIP_INTRINSIC_RESERVED: compiler-owned type cannot be redefined");
        if (decl.name == "String" || decl.name == "string" || callable_nominal_name(decl.name) || entry_builtin_name(decl.name))
            fail("TYPE_DECL_RESERVED_BUILTIN: compiler-owned nominal type name '" +
                 decl.name + "' cannot be redefined");
        if (decl.kind == TypeOnlyDecl::Kind::Alias) {
            if (token_.text == "<")
                fail("TYPE_ONLY_GENERIC_UNSUPPORTED: native aliases are non-generic in descriptor v1");
            // 'declare type' and 'define type' share this exact grammar.
            // Incomplete 'declare type Code;' never creates an alias.
            if (alias_as_spelling) {
                if (token_.text != "as")
                    fail("TYPE_ONLY_INCOMPLETE_DEFINITION: define type alias requires 'as <type>'");
                advance();
            } else {
                if (token_.text != "=")
                    fail("TYPE_ONLY_INCOMPLETE_DEFINITION: declare type and define type"
                         " both require '= <type>'");
                require("=");
            }
            decl.alias_target = type_alias_target();
            if (denotation && token_.text != ";")
                fail("TYPE_DENOTE_RHS_UNSUPPORTED: only complete scalar type expressions admitted");
            type_alias_constraints(decl);
            require(";");
            scalar_alias_targets_.emplace(decl.name, decl.alias_target);
            if (!decl.constraints.empty()) constrained_aliases_.insert(decl.name);
        } else {
            type_only_nominals_.insert(decl.name);
            if (accept("extends")) {
                do {
                    if (decl.parents.size() >= 32)
                        fail("TYPE_ONLY_PARENT_BUDGET: maximum 32 parent types");
                    decl.parents.push_back(identifier());
                } while (accept(","));
            }
            const bool braces = accept("{");
            if (!braces) require("as");
            std::unordered_set<std::string> member_names;
            while (token_.kind != Kind::End &&
                    token_.text != (braces ? "}" : "end")) {
                // Structural interface field layouts are not yet admitted.
                if (decl.kind == TypeOnlyDecl::Kind::Interface &&
                        token_.kind == Kind::Identifier && !reserved(token_.text) &&
                        peek_next().text == ":")
                    fail("native structural interface field requires verified shape metadata and ABI lowering");
                if (decl.methods.size() >= 128)
                    fail("TYPE_ONLY_MEMBER_BUDGET: maximum 128 method signatures");
                require("fnc");
                TypeOnlyDecl::Method method;
                method.name = identifier();
                require("(");
                std::unordered_set<std::string> formal_names;
                if (!accept(")")) {
                    do {
                        if (method.parameter_types.size() >= 32)
                            fail("TYPE_ONLY_PARAM_BUDGET: maximum 32 method parameters");
                        std::string type;
                        if (token_.kind == Kind::Identifier && !reserved(token_.text) &&
                                peek_next().text == ":") {
                            const std::string name = identifier();
                            if (!formal_names.insert(name).second)
                                fail("TYPE_ONLY_DUPLICATE_PARAM: duplicate method parameter '" + name + "'");
                            require(":");
                            type = type_only_scalar(false);
                        } else {
                            type = type_only_scalar(false);
                            const std::string name = identifier();
                            if (!formal_names.insert(name).second)
                                fail("TYPE_ONLY_DUPLICATE_PARAM: duplicate method parameter '" + name + "'");
                        }
                        method.parameter_types.push_back(std::move(type));
                    } while (accept(","));
                    require(")");
                }
                // Method overload identity is name + arity, not return type.
                const std::string key = method.name + "/" +
                    std::to_string(method.parameter_types.size());
                if (!member_names.insert(key).second)
                    fail("TYPE_ONLY_DUPLICATE_MEMBER: duplicate method slot '" + key + "'");
                if (!accept(":")) {
                    // '=' and '>' are separate lexer tokens: require adjacency.
                    if (token_.text != "=" || peek_next().text != ">" ||
                            peek_next().offset != token_.offset + 1)
                        fail("TYPE_ONLY_BAD_ARROW: signature requires contiguous => or :");
                    require("=");
                    require(">");
                }
                method.return_type = type_only_scalar(true);
                require(";");
                decl.methods.push_back(std::move(method));
            }
            require(braces ? "}" : "end");
        }
        if (program.type_only_declarations.size() >= 1024)
            fail("TYPE_ONLY_DECL_BUDGET: maximum 1024 type-only declarations");
        program.type_only_declarations.push_back(std::move(decl));
    }

    // After a comma-body separator: a second ',' is an empty item, while
    // 'end' means the trailing separator has no following item.
    void reject_missing_comma_item() const {
        if (token_.text == ",")
            fail("native comma expression body contains an empty item");
        if (token_.text == "end")
            fail("native comma expression body requires item after ','");
    }

    void validate_actor_forwards(const Program& program) const {
        std::unordered_set<std::string> declared;
        for (const auto& actor : program.actors) {
            if (!declared.insert(actor.name).second)
                fail("NATIVE_ACTOR_DUPLICATE_DEFINITION: duplicate actor '" + actor.name + "'");
        }
        for (const auto& forward : actor_forwards_) {
            const std::string& name = forward.first;
            if (forward.second != program.module)
                fail("NATIVE_ACTOR_FORWARD_SCOPE: actor forward crosses a module boundary");
            // Reject collisions even if an actor of this name also exists:
            // no parser-order resolution between class and actor symbols.
            for (const auto& cls : program.classes)
                if (cls.name == name)
                    fail("NATIVE_ACTOR_FORWARD_KIND: actor forward collides with class '" + name + "'");
            if (!declared.count(name))
                fail("NATIVE_ACTOR_FORWARD_UNRESOLVED: actor forward has no same-source definition '" + name + "'");
        }
    }

    struct ForwardType {
        bool exported = false;
    };
    struct ScalarAlias {
        std::string target;
        bool exported = false;
    };

    void parse_type_forward() {
        const bool exported = accept("pub");
        if (!accept("type")) {
            if (token_.text == "interface" || token_.text == "trait") {
                fail("native trait/interface forward requires a verified type-level linker; unsupported");
            }
            fail("native declare supports only scalar type aliases; class/actor/enum/model unsupported");
        }
        const std::string name = identifier();
        if (name == "String" || name == "string" || name == "int" ||
                name == "bool" || reserved(name) || callable_nominal_name(name) ||
                entry_builtin_name(name) || native_ownership_intrinsic_name(name))
            fail("native forward type cannot shadow builtin or reserved types");
        if (token_.text == "<")
            fail("native generic type alias forward requires a verified monomorphization ABI");
        require(";");
        if (!forwards_.emplace(name, ForwardType{exported}).second) {
            fail("duplicate native forward type declaration '" + name + "'");
        }
        // Forward signatures are permitted after a matching definition in
        // the same scope, but never change the effective export authority.
        const auto existing = defined_type_aliases_.find(name);
        if (existing != defined_type_aliases_.end() && existing->second.exported != exported)
            fail("native forward type visibility mismatch for '" + name + "'");
    }

    void parse_scalar_type_alias(bool exported) {
        if (token_.text == "int" || token_.text == "bool")
            fail("native type alias cannot shadow a builtin or reserved language name");
        const std::string name = identifier();
        if (token_.text == "<")
            fail("native generic type alias requires a verified monomorphization ABI");
        if (types::protected_core_identity(name) ||
                name == "int" || name == "bool" || name == "string" ||
                name == "String" || reserved(name) ||
                callable_nominal_name(name) || entry_builtin_name(name) ||
                native_ownership_intrinsic_name(name))
            fail("native type alias cannot shadow a builtin or reserved language name");
        require("=");
        std::string target;
        if (accept("int")) target = "int";
        else if (accept("bool")) target = "bool";
        else if (accept("string") || accept("String")) {
            if (token_.text == "with" || token_.text == "as")
                fail("native refined string aliases require Zorde UTF-8/charset checks "
                     "and proof-preserving LLVM lowering; unsupported");
            fail("native string type alias ABI is not yet admitted");
        } else {
            // Do not eagerly copy the aliased layout: a forward chain may
            // resolve after this declaration. The second pass checks cycles,
            // missing definitions and the ultimate primitive scalar kind.
            const std::string candidate(token_.text);
            if (defined_type_aliases_.count(candidate) || forwards_.count(candidate))
                target = identifier();
            else fail("native type aliases currently require a declared int/bool scalar target");
        }
        if (token_.text == "with" || token_.text == "as")
            fail("native refined aliases require checked Zorde exact-int constraint ABI "
                 "and proof-preserving lowering; cannot erase with/as to int");
        require(";");
        if (defined_type_aliases_.count(name))
            fail("duplicate native type alias definition '" + name + "'");
        const auto forward = forwards_.find(name);
        if (forward != forwards_.end() && forward->second.exported != exported)
            fail("native forward type visibility mismatch for '" + name + "'");
        defined_type_aliases_.emplace(name, ScalarAlias{std::move(target), exported});
    }

    bool accept_scalar_alias(std::string_view expected) {
        const auto it = defined_type_aliases_.find(std::string(token_.text));
        if (it == defined_type_aliases_.end() || it->second.target != expected) return false;
        advance();
        return true;
    }

    bool accept_pending_scalar_alias(std::string& name) {
        // Generic parameters, classes and type-only traits/interfaces are not
        // silently erased to scalar aliases.
        const std::string candidate(token_.text);
        if (!scalar_alias_targets_.count(candidate))
            return false;
        name = identifier();
        return true;
    }

    void resolve_scalar_type_aliases(Program& program) {
        std::unordered_set<std::string> active;
        std::function<std::string(const std::string&, std::size_t)> resolve =
            [&](const std::string& name, std::size_t depth) -> std::string {
                if (depth > 64)
                    throw std::runtime_error("native type alias resolution depth exceeds 64");
                auto found = defined_type_aliases_.find(name);
                if (found == defined_type_aliases_.end())
                    throw std::runtime_error("unresolved native scalar type alias '" + name + "'");
                const std::string target = found->second.target;
                if (target == "int" || target == "bool") return target;
                if (!active.insert(name).second)
                    throw std::runtime_error("native type alias cycle involving '" + name + "'");
                // All edges are explicit same-scope forward or alias declarations.
                const std::string result = resolve(target, depth + 1);
                active.erase(name);
                found->second.target = result;
                return result;
            };
        for (auto& entry : defined_type_aliases_)
            (void)resolve(entry.first, 0);

        for (auto& fn : program.functions) {
            for (auto& param : fn.parameters) {
                if (param.pending_type_alias.empty()) continue;
                const std::string type = resolve(param.pending_type_alias, 0);
                if (type == "bool" && param.mode != Parameter::Mode::Value)
                    throw std::runtime_error("native bool borrow ABI is not yet admitted; pass bool by value");
                param.scalar_type = type == "bool" ? ScalarType::Bool : ScalarType::I64;
                param.pending_type_alias.clear();
            }
            if (!fn.pending_return_type_alias.empty()) {
                const std::string type = resolve(fn.pending_return_type_alias, 0);
                fn.return_type = type == "bool" ? ScalarType::Bool : ScalarType::I64;
                fn.pending_return_type_alias.clear();
            }
        }
    }

    Token peek_next() const {
        Lexer next_lexer = lexer_;
        return next_lexer.next();
    }

    enum class MacroKind { ConstIntQuote, SyntaxExprIdentity, SyntaxExprLiteralTwice };
    static constexpr std::size_t kMaxNativeMacroDefinitions = 8;
    static constexpr std::size_t kMaxNativeMacroExpansions = 128;

    void require_macro(std::string_view token) {
        if (!accept(token))
            fail("NATIVE_MACRO_EXPANDER_REQUIRED: unsupported macro signature/body or invocation; expected '" +
                 std::string(token) + "'; runtime fallback is forbidden");
    }

    // Keep compiler-only tags and ownership spellings out of macro bindings.
    // Diagnose these before identifier(), including tokens classified as
    // keywords, so unused invalid declarations fail with the macro category.
    static bool reserved_macro_binding(std::string_view name) {
        return name == "quote" || name == "unquote" || name == "eval" ||
               name == "const" || name == "syntax" || name == "expr" ||
               name == "Const" || name == "Syntax" || name == "Expr" ||
               name == "int" || name == "rt" || name == "define" ||
               name == "pub" || name == "macro" || name == "return" ||
               name == "fnc" || name == "main";
    }

    // Only three syntactically closed typed AST forms may cross this boundary.
    // Macro bodies are checked at declaration even when never invoked.
    void macro_declaration() {
        if (macros_.size() >= kMaxNativeMacroDefinitions)
            fail("NATIVE_MACRO_BUDGET: declaration budget exceeded; runtime fallback is forbidden");
        if (reserved_macro_binding(token_.text))
            fail("NATIVE_MACRO_EXPANDER_REQUIRED: reserved macro declaration name; runtime fallback is forbidden");
        const std::string name = identifier();
        if (!macros_.emplace(name, MacroKind::ConstIntQuote).second)
            fail("NATIVE_MACRO_EXPANDER_REQUIRED: duplicate macro declaration; runtime fallback is forbidden");
        require_macro("(");
        MacroKind kind;
        if (accept("Const")) {
            require_macro("<"); require_macro("int"); require_macro(">");
            kind = MacroKind::ConstIntQuote;
        } else if (accept("Syntax")) {
            require_macro("<"); require_macro("Expr"); require_macro(">");
            kind = MacroKind::SyntaxExprIdentity;
        } else {
            fail("NATIVE_MACRO_EXPANDER_REQUIRED: only Const<int> or Syntax<Expr> accepted before LLVM IR; runtime fallback is forbidden");
        }
        if (reserved_macro_binding(token_.text))
            fail("NATIVE_MACRO_EXPANDER_REQUIRED: reserved macro parameter; runtime fallback is forbidden");
        const std::string parameter = identifier();
        require_macro(")"); require_macro("->");
        require_macro("Syntax"); require_macro("<"); require_macro("Expr"); require_macro(">");
        require_macro("{"); require_macro("return");
        if (kind == MacroKind::ConstIntQuote) {
            require_macro("quote"); require_macro("(");
            if (identifier() != parameter)
                fail("NATIVE_MACRO_EXPANDER_REQUIRED: Const<int> quote must use exact parameter; runtime fallback is forbidden");
            require_macro(")");
        } else if (accept("quote")) {
            // Conservative Java/Graal typed-template parity: quote of two
            // direct, same-parameter unquote slots with exactly one '+'.
            // This cannot introduce identifiers, calls, generated names or
            // runtime authority. Duplicating non-literal syntax is refused
            // at invocation until ownership/copyability can be proven.
            require_macro("(");
            require_macro("unquote"); require_macro("(");
            if (identifier() != parameter)
                fail("NATIVE_MACRO_EXPANDER_REQUIRED: first unquote must use the declared Syntax<Expr> parameter; runtime fallback is forbidden");
            require_macro(")"); require_macro("+");
            require_macro("unquote"); require_macro("(");
            if (identifier() != parameter)
                fail("NATIVE_MACRO_EXPANDER_REQUIRED: second unquote must use the same Syntax<Expr> parameter; runtime fallback is forbidden");
            require_macro(")"); require_macro(")");
            kind = MacroKind::SyntaxExprLiteralTwice;
        } else if (identifier() != parameter) {
            fail("NATIVE_MACRO_EXPANDER_REQUIRED: Syntax<Expr> identity must use exact parameter; runtime fallback is forbidden");
        }
        require_macro(";"); require_macro("}");
        macros_.at(name) = kind;
    }

    // Constant evaluation visits the already parsed expression AST, never
    // interpolates source text and never executes any host/guest call.
    std::int64_t macro_const_int(const Expression& value, std::size_t depth = 0,
                                 std::size_t* visited = nullptr) {
        std::size_t initial = 0;
        if (!visited) visited = &initial;
        if (++*visited > 512)
            fail("NATIVE_MACRO_BUDGET: constant AST node limit exceeded (512); runtime fallback is forbidden");
        if (depth > 64)
            fail("NATIVE_MACRO_BUDGET: constant expression nesting exceeds 64; runtime fallback is forbidden");
        using K = Expression::Kind;
        if (value.kind == K::Integer) return value.integer;
        std::int64_t a = 0, b = 0, out = 0;
        if (value.kind == K::Negate && value.left) {
            a = macro_const_int(*value.left, depth + 1, visited);
            if (__builtin_sub_overflow(std::int64_t{0}, a, &out))
                fail("NATIVE_MACRO_CONST_OVERFLOW: checked compile-time i64 overflow; runtime fallback is forbidden");
            return out;
        }
        if ((value.kind == K::Add || value.kind == K::Subtract ||
                value.kind == K::Multiply) && value.left && value.right) {
            a = macro_const_int(*value.left, depth + 1, visited);
            b = macro_const_int(*value.right, depth + 1, visited);
            bool overflow = value.kind == K::Add
                    ? __builtin_add_overflow(a, b, &out)
                    : value.kind == K::Subtract
                    ? __builtin_sub_overflow(a, b, &out)
                    : __builtin_mul_overflow(a, b, &out);
            if (overflow)
                fail("NATIVE_MACRO_CONST_OVERFLOW: checked compile-time i64 overflow; runtime fallback is forbidden");
            return out;
        }
        fail("NATIVE_MACRO_CONST_UNCLOSED: Const<int> needs a closed literal AST; runtime fallback is forbidden");
    }

    std::unique_ptr<Expression> macro_expression(const std::string& name,
                                                  std::size_t offset) {
        const auto it = macros_.find(name);
        if (it == macros_.end())
            fail("NATIVE_MACRO_EXPANDER_REQUIRED: undeclared macro invocation before LLVM IR; runtime fallback is forbidden");
        if (++macro_expansions_ > kMaxNativeMacroExpansions)
            fail("NATIVE_MACRO_BUDGET: expansion count exceeded; runtime fallback is forbidden");
        require_macro("!");
        require_macro("(");
        const MacroKind kind = it->second;
        if (kind == MacroKind::ConstIntQuote) {
            require_macro("const");
            // Ordinary expressions stop at parser depth 64. A const-input
            // expression must admit *64 AST edges* as well as its enclosing
            // macro syntax, so allow a small, bounded parser margin here.
            // The const evaluator still enforces depth 64 / 512 visits.
            struct MacroConstParseScope {
                std::size_t& depth;
                explicit MacroConstParseScope(std::size_t& value) : depth(value) { ++depth; }
                ~MacroConstParseScope() { --depth; }
            };
            std::unique_ptr<Expression> argument;
            {
                MacroConstParseScope scope(macro_const_parse_depth_);
                argument = expression();
            }
            require_macro(")");
            const std::int64_t constant = macro_const_int(*argument);
            auto result = make_expression(Expression::Kind::Integer, offset);
            result->integer = constant;
            return result;
        }
        require_macro("syntax"); require_macro("expr");
        auto argument = expression();
        require_macro(")");
        if (kind == MacroKind::SyntaxExprLiteralTwice) {
            // A pre-typecheck expander cannot know if a name is copyable,
            // actor-owned, effectful or move-only. Only a single closed
            // integer literal may be used twice, with fresh AST identities
            // for BOTH emitted occurrences (no shared or reused Expr*).
            if (!argument || argument->kind != Expression::Kind::Integer)
                fail("NATIVE_MACRO_EXPANDER_REQUIRED: repeated unquote requires a closed integer literal; no ownership/effect duplication is permitted; runtime fallback is forbidden");
            // LLVM's ordinary i64 add wraps unless separately checked. Do
            // not introduce a silently wrapping expression when statically
            // duplicating a proven constant: reject overflow before IR.
            std::int64_t checked_sum = 0;
            if (__builtin_add_overflow(argument->integer, argument->integer, &checked_sum))
                fail("NATIVE_MACRO_CONST_OVERFLOW: repeated literal quote exceeds signed i64; runtime fallback is forbidden");
            auto result = make_expression(Expression::Kind::Add, offset);
            result->left = make_expression(Expression::Kind::Integer, argument->offset);
            result->right = make_expression(Expression::Kind::Integer, argument->offset);
            result->left->integer = argument->integer;
            result->right->integer = argument->integer;
            return result;
        }
        // Single-use forwarding preserves the caller's AST and ownership
        // semantics; no new identifier, duplicate, capture, or runtime JIT.
        return argument;
    }

    bool macro_invocation_ahead() const {
        if (token_.kind != Kind::Identifier) return false;
        Lexer probe = lexer_;
        Token next = probe.next();
        std::size_t qualifiers = 0;
        while (next.text == "." && qualifiers++ < 32) {
            const Token member = probe.next();
            if (member.kind != Kind::Identifier) return false;
            next = probe.next();
        }
        return next.text == "!";
    }

    void built_in_actor_threads_enum() {
        if (actor_threads_enum_seen_)
            fail("duplicate MaxActorThreads enum definition");
        require("MaxActorThreads");
        require("as");
        constexpr std::string_view tiers[] = {"LOW", "MEDIUM", "HIGH"};
        constexpr std::string_view numbers[] = {"1", "2", "3"};
        for (std::size_t i = 0; i < 3; ++i) {
            require(tiers[i]);
            require("int");
            require("=");
            if (token_.kind != Kind::Integer || token_.text != numbers[i])
                fail("MaxActorThreads backing value must be the canonical integer");
            advance();
            accept(";");
        }
        require("end");
        actor_threads_enum_seen_ = true;
    }

    MaxActorThreads actor_max_threads_attribute() {
        require("ActorMaxThreads");
        require("(");
        require("MaxActorThreads");
        require(".");
        MaxActorThreads level = MaxActorThreads::LOW;
        if (accept("LOW")) level = MaxActorThreads::LOW;
        else if (accept("MEDIUM")) level = MaxActorThreads::MEDIUM;
        else if (accept("HIGH")) level = MaxActorThreads::HIGH;
        else fail("@ActorMaxThreads requires MaxActorThreads.LOW/MEDIUM/HIGH");
        require(")");
        if (level != MaxActorThreads::LOW)
            fail("@ActorMaxThreads(MEDIUM/HIGH) requires compiler-proven per-turn actor state isolation; source parallel actors are not enabled");
        return level;
    }

    ModuleContract contract() {
        ModuleContract result;
        result.name = nominal_declaration_name();
        require("as");
        const bool braced = accept("{");
        std::unordered_set<std::string> seen;
        while (token_.kind != Kind::End
               && token_.text != (braced ? "}" : "end")) {
            ContractMethod method;
            if (!accept("fnc")) {
                fail("native i64 contracts only admit fnc signatures");
            }
            method.name = identifier();
            if (!seen.insert(method.name).second) {
                fail("duplicate native module contract method");
            }
            require("(");
            std::unordered_set<std::string> parameter_names;
            if (!accept(")")) {
                do {
                    Parameter::Mode mode = Parameter::Mode::Value;
                    if (token_.text == "borrow") {
                        const auto marker_offset = token_.offset + token_.text.size();
                        advance();
                        if (token_.text == "!" && token_.offset == marker_offset) advance();
                        mode = accept("mut") ? Parameter::Mode::BorrowMut
                                             : Parameter::Mode::Borrow;
                    }
                    require("int");
                    if (!parameter_names.insert(identifier()).second)
                        fail("duplicate native module contract parameter");
                    method.parameter_modes.push_back(mode);
                } while (accept(","));
                require(")");
            }
            const auto arrow_next = peek_next();
            if (token_.text != "=" || arrow_next.text != ">"
                    || arrow_next.offset != token_.offset + 1)
                fail("contract signatures require contiguous '=>'");
            require("=");
            require(">");
            require("int");
            require(";");
            result.methods.push_back(std::move(method));
        }
        require(braced ? "}" : "end");
        if (result.methods.empty()) fail("empty native module contract is unsupported");
        return result;
    }

    ActorDecl actor_declaration() {
        ActorDecl actor;
        actor.offset = token_.offset;
        actor.name = nominal_declaration_name();
        if (callable_nominal_name(actor.name))
            fail("callable signatures cannot be declared as nominal actor types");
        if (entry_builtin_name(actor.name))
            fail("builtin Entry is compiler-owned and cannot be declared as a nominal actor type");
        // The native stage-0 actor ABI accepts exactly one signed int
        // application mail type through on_message(int). Preserve this
        // explicit header bit in the actor AST rather than treating it as
        // authorization for generic ActorMail<T> or supervisor CONTROL.
        if (accept("receives")) {
            if (token_.text != "int")
                fail("NATIVE_ACTOR_RECEIVES_TYPE_UNSUPPORTED: native actor mailbox is int-only");
            advance();
            actor.declared_receives_i64 = true;
            if (token_.text == "|")
                fail("NATIVE_ACTOR_RECEIVES_UNION_UNSUPPORTED: native actor lacks sum-message lowering");
            if (token_.text == "receives")
                fail("NATIVE_ACTOR_RECEIVES_DUPLICATE: duplicate receives clause");
        }
        if (token_.text == "sends")
            fail("NATIVE_ACTOR_SENDS_EFFECT_UNSUPPORTED: transitive message effect checking is not implemented");
        if (token_.text == "receives")
            fail("NATIVE_ACTOR_RECEIVES_DUPLICATE: duplicate receives clause");
        // The native scalar bootstrap has no actor-superclass layout, trait
        // witness table or interface dispatch. A generic 'expected as' error
        // obscures this crucial fail-closed boundary.
        if (token_.text == "extends" || token_.text == "implements" || token_.text == "impl") {
            fail("native actor extends/implements requires actor inheritance, trait/interface dispatch and sealed-state lowering; unsupported");
        }
        require("as");
        const bool braced = accept("{");
        // An explicit method marker does not authorize runtime ingress.
        // The legacy on_message ABI cannot authenticate ActorMail<T>.
        auto explicit_receive = [&]() {
            return token_.text == "mtd" && peek_next().text == "receive";
        };
        if (token_.text == "receive" || explicit_receive()) {
            fail("native actor receive/private abstract slots unsupported: ActorMail<T>, explicit/implicit Self receiver, originating-slot authority and trusted mailbox virtual dispatch lowering required; no IR may be emitted; native ActorMail<T> receive and actor outputs require typed message and mailbox lowering; unsupported");
        }
        if (token_.text == "state") {
            fail("native actor state { ... } requires sealed handle_state lowering; legacy scalar actor fields are not this contract");
        }
        std::unordered_set<std::string> names;
        while (token_.text == "let" || token_.text == "const" || token_.text == "val") {
            if (actor.fields.size() == 16) fail("native actor field limit exceeded (16)");
            LocalBinding field;
            field.offset = token_.offset;
            field.field_mutable = token_.text == "let";
            advance();
            // Canonical type-first `let int total = 0;` or native `let total: int = 0;`.
            const bool type_first = accept("int");
            field.name = identifier();
            if (!names.insert(field.name).second) fail("duplicate actor field '" + field.name + "'");
            if (!type_first) {
                require(":");
                require("int");
            }
            require("=");
            field.initializer = expression();
            require(";");
            actor.fields.push_back(std::move(field));
        }
        if (token_.text == "final") {
            fail("native final actor fields require typed field initialization and ownership lowering");
        }
        // Canonical receive / private abstract hooks are trusted runtime ingress,
        // never legacy on_message(int). Reject both Self spellings before
        // attempting method lowering; never accidentally interpret a hook as
        // an actor field or untrusted callable entrypoint.
        if (token_.text == "receive" || explicit_receive() || token_.text == "external" ||
                (token_.text == "pub" && peek_next().text == "receive") ||
                (token_.text == "private" && peek_next().text == "abstract") ||
                token_.text == "abstract")
            fail("NATIVE_ACTOR_INGRESS_UNSUPPORTED: native actor receive/private abstract slots unsupported: receive/private abstract hooks require compiler-owned mailbox dispatch; no IR emitted");
        if (token_.text == "receive" || at_private_abstract_member())
            fail("native actor receive/private abstract slots unsupported: ActorMail<T>, explicit/implicit Self receiver, originating-slot authority and trusted mailbox virtual dispatch lowering required; no IR may be emitted");
        if (actor.fields.empty()) fail("actor requires at least one scalar field");
        Function method;
        method.offset = token_.offset;
        method.exported = accept("pub");
        if (token_.text == "receive" || explicit_receive()) {
            fail("native actor receive/private abstract slots unsupported: ActorMail<T>, explicit/implicit Self receiver, originating-slot authority and trusted mailbox virtual dispatch lowering required; no IR may be emitted; native ActorMail<T> receive and actor outputs require typed message and mailbox lowering; unsupported");
        }
        if (!method.exported) fail("native actor requires pub on_message(int)");
        // Match the Java frontend's declaration spelling contract. The native
        // actor subset still lowers only on_message(int) and cannot admit
        // arbitrary methods, static fnc members or suspension frames.
        // Only the plural 'suspends' keyword marks an effectful actor method.
        // The singular legacy 'suspend' spelling remains deliberately denied.
        if (token_.text == "suspend")
            fail("native suspends actor method requires continuation lowering");
        const bool suspends_actor = accept("suspends");
        // Actor method modifiers have their own admission boundary. Do not
        // allow the fixed-int actor subset to parse these as method names or
        // quietly route a read declaration through the legacy write lane.
        if (at_unsupported_critical_mode()) {
            fail("native reader/writer critical declaration requires compiler-checked RW gate and scheduler-owned logical permits");
        }
        if (accept("static")) {
            if (accept("method") || accept("mtd")) fail("static method is invalid; use static fnc");
            fail("native actor static fnc requires separate member lowering");
        }
        if (suspends_actor) {
            if (!accept("fnc") && !accept("mtd"))
                fail("ATTO_TASK_E_SUSPENDS_DECL: use 'suspends fnc' or 'suspends mtd'");
        } else if (!accept("fnc")) {
            if (token_.text == "method") fail("obsolete method introducer; use mtd");
            accept("mtd"); // optional synchronous actor method marker
        }
        if (at_unsupported_critical_mode()) {
            fail("native reader/writer critical declaration requires compiler-checked RW gate and scheduler-owned logical permits");
        }
        if (token_.text == "receive")
            fail("NATIVE_ACTOR_INGRESS_UNSUPPORTED: native actor receive/private abstract slots unsupported: receive requires compiler-owned mailbox dispatch; no IR emitted");
        method.name = identifier();
        if (method.name != "on_message") fail("native actor supports only on_message");
        require("(");
        if (token_.text == "@") fail("native @Default actor method formal requires checked annotation ABI lowering");
        require("int");
        Parameter param;
        param.name = identifier();
        method.parameters.push_back(std::move(param));
        require(")");
        require_return_type_separator();
        require("int");
        require("{");
        actor_handler_active_ = true;
        struct HandlerScope { bool& flag; ~HandlerScope() { flag = false; } } handler_scope{actor_handler_active_};
        if (suspends_actor) {
            // One capture-free child and an explicit await.
            // No actor 'self'/field, mutable borrow, method argument or guest
            // closure can escape into the suspended frame. The hosted
            // backend emits the child and the return continuation separately.
            SourceTaskI64Binding task;
            task.offset = token_.offset;
            if (token_.text != "let" || peek_next().text != "Task")
                fail("ATTO_TASK_E_ACTOR_TASK_SHAPE: suspends actor requires one Task<int> binding");
            require("let");
            require("Task");
            require("<");
            require("int");
            require(">");
            task.name = identifier();
            if (task.name == method.parameters.front().name ||
                    names.count(task.name))
                fail("ATTO_TASK_E_ACTOR_CAPTURE: Task binding shadows actor state or parameter");
            require("=");
            require("task");
            require("{");
            while (token_.text == "await" || token_.text == "rt") {
                if (task.steps.size() == ORES_SOURCE_ACTOR_TASK_MAX_STEPS)
                    fail("ATTO_TASK_E_ACTOR_STEP_BUDGET: too many actor child suspension steps");
                using Step = SourceTaskI64Binding::Step;
                if (accept("rt")) {
                    require("cooperate");
                    task.steps.push_back({Step::Kind::Cooperate, 0});
                } else {
                    require("await");
                    if (accept("std")) { require("."); require("time"); require("."); }
                    require("sleep");
                    require("(");
                    task.steps.push_back({Step::Kind::Sleep, duration_literal_ns()});
                    require(")");
                }
                require(";");
            }
            require("return");
            task.result = expression();
            require(";");
            require("}");
            require(";");
            if (!native_capture_free_task_tree(*task.result))
                fail("ATTO_TASK_E_ACTOR_CAPTURE: actor Task<int> must be capture-free and scalar");
            require("return");
            require("await");
            const std::string awaited = identifier();
            if (awaited != task.name)
                fail("ATTO_TASK_E_ACTOR_TASK_AWAIT: await must consume the exact owned Task<int>");
            require(";");
            require("}");
            task.awaited = true;
            method.actor_task_await_name = task.name;
            method.source_tasks.push_back(std::move(task));
            // A non-null placeholder keeps existing source AST visitors safe.
            // The hosted backend uses the task plan instead of this result.
            method.result = make_expression(Expression::Kind::Integer, method.offset);
            actor.on_message = std::move(method);
            if (braced) require("}");
            else require("end");
            return actor;
        }
        // The first compiler-lowered per-message owned value slice is
        // deliberately synchronous and immutable. Handler temporaries are
        // allocated in the existing actor heap and dropped before returning;
        // borrow/take/await need separate lifetime-aware lowering.
        while ((token_.text != "return" && token_.text != "^")) {
            if (token_.kind == Kind::End || token_.text == "}") fail("actor handler requires return");
            if (token_.text == "await" ||
                (token_.text == "let" && peek_next().text == "Task"))
                fail("ATTO_TASK_E_SUSPENDS_REQUIRED: actor task/await requires suspends fnc or suspends mtd");
            // The legacy capture-free Task<int> bridge uses a synthetic
            // scheduler. It cannot preserve this actor's pool, incarnation,
            // sealed state or physical STOP barrier. Reject at source
            // admission, before any AOT artifact could use that ABI.
            if (token_.text == "let" && peek_next().text == "Task")
                fail("native actor task blocks require actor-owned scheduler continuation lowering; foreign Task pool is forbidden");
            if (token_.text == "const") {
                if (!method.actor_field_writes.empty())
                    fail("native actor owned temporaries must precede field writes");
                if (!experimental_owned_int_)
                    fail("experimental owned int requires --experimental-owned-int");
                LocalBinding local;
                local.offset = token_.offset;
                advance();
                local.name = identifier();
                if (local.name == method.parameters.front().name ||
                        names.count(local.name))
                    fail("actor temporary shadows a field or parameter");
                if (method.locals.size() >= 8)
                    fail("native actor temporary owner limit exceeded (8)");
                require(":");
                require("owned");
                require("int");
                require("=");
                local.initializer = expression();
                if (!native_constructor_scalar_tree(*local.initializer))
                    fail("native actor owned temporary requires pure scalar initializer");
                require(";");
                if (!names.insert(local.name).second)
                    fail("duplicate actor temporary owner");
                local.heap_owned = true;
                method.locals.push_back(std::move(local));
                continue;
            }
            ActorFieldWrite write;
            write.offset = token_.offset;
            if (accept("self")) require(".");
            write.field = identifier();
            require("=");
            write.expression = expression();
            require(";");
            method.actor_field_writes.push_back(std::move(write));
        }
        require_return_marker();
        if (token_.text == "await")
            fail("ATTO_TASK_E_SUSPENDS_REQUIRED: await requires suspends fnc or suspends mtd");
        method.result = expression();
        if (!method.locals.empty()) {
            // This slice has one drop epilogue. No taken/moved or borrowed
            // reference can escape the handler in its scalar return value.
            if (!native_constructor_scalar_tree(*method.result))
                fail("native actor owned temporary return requires pure scalar expression");
            for (const auto& write : method.actor_field_writes)
                if (!native_constructor_scalar_tree(*write.expression))
                    fail("native actor owned temporary field write requires pure scalar expression");
        }
        require(";");
        require("}");
        actor.on_message = std::move(method);
        if (braced) require("}");
        else require("end");
        return actor;
    }

    /** Keep only public primitive field descriptors; never copy class bodies. */
    void remember_class_scalar_fields(const ClassDecl& klass) {
        if (public_class_fields_.count(klass.name))
            fail("native structural field contract cannot shadow a prior class");
        auto& fields = public_class_fields_[klass.name];
        for (const auto& field : klass.fields) {
            if (!field.public_member || field.int_array ||
                    !field.class_name.empty() || !field.sum_type.empty())
                continue;
            if (field.scalar_type == ScalarType::I64 ||
                    field.scalar_type == ScalarType::Bool)
                fields.emplace(field.name, field.scalar_type);
        }
    }

    ClassDecl class_declaration() {
        ClassDecl result;
        // Consume the nominal exactly once, retaining all protected-name gates.
        if (token_.text == "Result" || token_.text == "Option")
            fail("native builtin Result/Option names cannot be redefined as classes");
        result.name = nominal_declaration_name();
        if (token_.text == "permits")
            fail("native sealed/final/permits hierarchy unsupported");
        if (result.name == "Option" || result.name == "Result") fail("native sum type names are compiler-owned");
        if (callable_nominal_name(result.name))
            fail("callable signatures cannot be declared as nominal class types");
        if (entry_builtin_name(result.name))
            fail("builtin Entry is compiler-owned and cannot be declared as a nominal class type");
        if (token_.text == "extends" || token_.text == "from")
            fail("NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native class inheritance requires originating-slot authority and vtable lowering; no IR emitted; native class inheritance/virtual slots unsupported");
        // A class header may look like Java/Rust inheritance syntax, but native
        // flat-class codegen has no parent layout, dynamic method table, or
        // checked superclass/interface witness. Reject explicitly, before
        // producing any LLVM IR, instead of mis-parsing or silently flattening.
        if (token_.text == "extends" || token_.text == "implements" || token_.text == "impl")
            fail("NATIVE_CLASS_INHERITANCE_UNSUPPORTED: native class inheritance/virtual slots unsupported: native class extends/implements needs verified parent layout and virtual/trait method dispatch; no LLVM IR may be emitted");
        require("as");
        std::unordered_set<std::string> seen;
        std::unordered_set<std::string> checked_fresh_arrays;
        std::size_t last_fresh_array = 0;
        while (token_.text != "end") {
            if (token_.kind == Kind::End) fail("expected 'end'");
            if (token_.text == "abstract" ||
                    (token_.text == "private" && peek_next().text == "abstract") ||
                    (token_.text == "pub" && peek_next().text == "abstract"))
                fail("NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native private abstract method slots unsupported: private abstract virtual slots need originating-declaration override proof; no IR emitted");
            if (at_private_abstract_member())
                fail("NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native private abstract method slots unsupported: general class inheritance, originating-declaration virtual dispatch and trusted actor-hook lowering required; no IR may be emitted");
            if (token_.text == "abstract")
                fail("native abstract class methods unsupported: virtual slot layout and override dispatch lowering required; no IR may be emitted");
            const bool publicly_visible = accept("pub");
            if (!publicly_visible) accept("private");
            if (token_.text == "abstract")
                fail("NATIVE_PRIVATE_ABSTRACT_UNSUPPORTED: native private abstract method slots unsupported: abstract method slots cannot lower as scalar fields or methods; no IR emitted");
            // 'mtd' and legacy 'fnc' are contextual class
            // method introducers only when followed by a callable name and
            // then '(' or '<'. A bare method literally named mtd() or
            // method() must retain its own selector and receiver ABI.
            // Probe a *copy* of the lexer so malformed/doubled markers cannot
            // mutate parser position or bypass ordinary method admission.
            bool method_marker = false;
            if (token_.text == "mtd" || token_.text == "method" || token_.text == "fnc") {
                Lexer look = lexer_;
                const Token name = look.next();
                const bool prefix_method = scalar_return_prefix_ahead(name, look);
                const Token after = look.next();
                // Reject stacked introducers at the declaration boundary
                // rather than letting "mtd method foo()" fall into native
                // field parsing with an unrelated generic diagnostic.
                if ((name.text == "mtd" || name.text == "method" || name.text == "fnc") &&
                    after.kind == Kind::Identifier) {
                    const Token following = look.next();
                    if (following.text == "(" || following.text == "<")
                        fail("native duplicate instance method introducer");
                }
                if (prefix_method || (name.kind == Kind::Identifier &&
                    (!reserved(name.text) || name.text == "pattern") &&
                    (after.text == "(" || after.text == "<"))) {
                    if (token_.text == "method") fail("obsolete method introducer; use mtd");
                    advance();
                    method_marker = true;
                }
            }
            const bool method_ahead = scalar_return_prefix_ahead() ||
                (token_.kind == Kind::Identifier && token_.text != "constructor" && token_.text != "initialize" && (!reserved(token_.text) || token_.text == "pattern")
                && [&] { Lexer look = lexer_; const auto next = look.next().text; return next == "(" || next == "<"; }());
            if (method_marker && !method_ahead)
                fail("native method introducer must precede a callable signature");
            if (method_ahead) {
                auto method = function(result.name, publicly_visible);
                ClassMethod signature;
                signature.name = method.name.substr(result.name.size() + 1);
                signature.arity = native_source_value_arity(method.parameters.size(), true);
                signature.public_member = publicly_visible;
                signature.mutable_receiver = method.parameters.front().mode == Parameter::Mode::BorrowMut;
                for (const auto& prior : result.methods)
                    if (prior.name == signature.name && prior.arity == signature.arity)
                        fail("duplicate native method name/arity '" + signature.name +
                             "/" + std::to_string(signature.arity) +
                             "' (self receiver does not count toward arity)");
                result.methods.push_back(std::move(signature));
                methods_.push_back(std::move(method));
                continue;
            }
            if (token_.text == "constructor" || token_.text == "initialize") {
                const bool typed_initialize = token_.text == "initialize";
                advance();
                if (result.explicit_constructor)
                    fail("native class may declare only one scalar constructor/initialize");
                result.explicit_constructor = true;
                result.constructor_exported = publicly_visible;
                require("(");
                std::unordered_set<std::string> params;
                if (!accept(")")) {
                    do {
                        if (result.constructor_parameters.size() == 16)
                            fail("native scalar constructor parameter limit exceeded (16)");
                        if (token_.text == "@")
                            fail("native @Default constructor formal requires checked constant and constructor ABI lowering");
                        require("int");
                        std::string name = identifier();
                        if (!params.insert(name).second)
                            fail("duplicate native constructor parameter '" + name + "'");
                        result.constructor_parameters.push_back(std::move(name));
                        result.constructor_parameter_types.push_back(ScalarType::I64);
                    } while (accept(","));
                    require(")");
                }
                if (typed_initialize) {
                    if (!accept("->") && !accept(":"))
                        fail("initialize(...) requires an explicit '-> void' or ': void'");
                    if (token_.text != "void")
                        fail("initialize(...) must return void");
                    const auto return_type_end = token_.offset + token_.text.size();
                    advance();
                    // Bare end-delimited bodies must start on a new physical
                    // source line; otherwise a following class member can be
                    // incorrectly consumed as an initializer statement.
                    const bool delimited = accept("::");
                    const bool braced = !delimited && accept("{");
                    if (!braced && !delimited) {
                        if (token_.text == "as")
                            fail("callable bodies cannot use 'as'");
                        if (source_.substr(return_type_end,
                                token_.offset - return_type_end).find_first_of("\r\n") == std::string_view::npos)
                            fail("initialize body requires '::', '{', or a newline after void");
                    }
                    const auto closer = braced ? "}" : "end";
                    std::unordered_set<std::string> initialized;
                    while (token_.text != closer) {
                        if (token_.kind == Kind::End)
                            fail("unterminated initialize body");
                        if (accept("return")) {
                            require(";");
                            if (token_.text != closer)
                                fail("initialize may return only after the complete field assignment sequence");
                            break;
                        }
                        // First native subset: exactly one direct scalar
                        // assignment per uninitialized fixed slot. Reject
                        // aliases, calls, loops, callbacks and nested CFG
                        // rather than claim an unproven no-self-escape check.
                        require("self");
                        require(".");
                        const std::string field_name = identifier();
                        require("=");
                        const std::string arg_name = identifier();
                        require(";");
                        if (params.find(arg_name) == params.end())
                            fail("initialize fixed-field assignment requires an int constructor parameter");
                        if (!initialized.insert(field_name).second)
                            fail("initialize writes a fixed field more than once");
                        auto field = std::find_if(result.fields.begin(), result.fields.end(),
                            [&](const ClassField& f) { return f.name == field_name; });
                        if (field == result.fields.end())
                            fail("initialize assigns an unknown class field");
                        if (!field->final_field || !field->constructor_argument ||
                                field->initializer_expression ||
                                field->int_array || !field->class_name.empty() ||
                                !field->sum_type.empty() || field->scalar_type != ScalarType::I64)
                            fail("initialize may fill only uninitialized fixed int slots");
                        field->initializer_expression = std::make_unique<Expression>();
                        field->initializer_expression->kind = Expression::Kind::Variable;
                        field->initializer_expression->name = arg_name;
                        field->constructor_argument = false;
                    }
                    require(closer);
                    for (const auto& field : result.fields)
                        if (field.constructor_argument)
                            fail("initialize must assign every uninitialized fixed class field exactly once");
                    // The typed initializer consumed its own body and closer.
                    continue;
                }
                require("{");
                // A deliberately narrow initialization-only body: direct
                // parameter-to-blank-int or mutable-literal-default assignments
                // are pure and total and use existing constructor initializer
                // slots without a new effect/ownership or evaluation-order ABI.
                // Never permit repeated assignment, final-field overwrite,
                // nonliteral default replacement, field reads, arithmetic,
                // calls, branches, or array/nested-owner writes here.
                while (accept("self")) {
                    require(".");
                    const auto target = identifier();
                    require("=");
                    const auto source_offset = token_.offset;
                    auto field = std::find_if(result.fields.begin(), result.fields.end(),
                        [&](const ClassField& item) { return item.name == target; });
                    // Only a fresh empty int array, using the existing checked
                    // class field allocation/shadow path. Allocation ordering
                    // must agree with the declaration-order lowering.
                    if (token_.text == "new") {
                        if (field == result.fields.end() || !field->constructor_argument ||
                                !field->int_array || !field->mutable_referent ||
                                field->array_element_type != ScalarType::I64 ||
                                !field->array_record_class.empty())
                            fail("E_CONSTRUCTOR_ARRAY_INIT: requires deferred mutable Array<int> field");
                        const auto index = static_cast<std::size_t>(field - result.fields.begin());
                        if (!checked_fresh_arrays.empty() && index <= last_fresh_array)
                            fail("E_CONSTRUCTOR_ARRAY_INIT: allocation order must match field declaration order");
                        require("new"); require("Array"); require("<"); require("int"); require(">");
                        require("("); require(")"); require(";");
                        last_fresh_array = index;
                        checked_fresh_arrays.insert(target);
                        field->constructor_argument = false;
                        continue;
                    }
                    const auto source = identifier();
                    require(";");
                    // A mutable int's literal declaration default is pure and
                    // unobservable before this restricted constructor finishes.
                    // Folding its direct parameter assignment into the existing
                    // initializer slot is safe; a second assignment sees a
                    // Variable initializer and is still rejected. Do not erase
                    // nonliteral defaults (which may trap), or overwrite finals.
                    const bool blank_int = field != result.fields.end() &&
                        field->constructor_argument && !field->initializer_expression;
                    const bool mutable_literal_int = field != result.fields.end() &&
                        !field->constructor_argument && !field->final_field &&
                        field->initializer_expression &&
                        field->initializer_expression->kind == Expression::Kind::Integer;
                    if (field == result.fields.end() || (!blank_int && !mutable_literal_int) ||
                            field->int_array || !field->class_name.empty() ||
                            !field->sum_type.empty() || field->scalar_type != ScalarType::I64)
                        fail("E_CONSTRUCTOR_FIELD_INIT: requires a blank scalar int field or a mutable scalar int literal default");
                    if (!params.count(source))
                        fail("E_CONSTRUCTOR_FIELD_INIT: source must be a declared int parameter");
                    field->initializer_expression = std::make_unique<Expression>();
                    field->initializer_expression->kind = Expression::Kind::Variable;
                    field->initializer_expression->name = source;
                    field->initializer_expression->offset = source_offset;
                    // Explicit constructor parameters, not the implicit
                    // positional field list, now determine the ABI.
                    field->constructor_argument = false;
                }
                if (accept_return_marker()) require(";");
                if (token_.text != "}")
                    fail("native scalar constructor body must be empty or contain only checked field initialization and 'return;'");
                require("}");
                continue;
            }
            if (result.explicit_constructor)
                fail("native scalar constructor must be the last class member");
            if (result.fields.size() == 16)
                fail("native class field limit exceeded (16)");
            const bool legacy_let = accept("let");
            ClassField field;
            field.public_member = publicly_visible;
            bool literal_const = false;
            bool val_alias = false;
            bool explicit_final = false;
            if (!legacy_let) {
                explicit_final = accept("final");
                field.final_field = explicit_final;
                if (explicit_final) literal_const = accept("const");
                else if (accept("const")) literal_const = field.final_field = true;
                else field.final_field = val_alias = accept("val");
            }
            const bool explicit_mut = accept("mut");
            if (val_alias && explicit_mut) fail("duplicate mut class field qualifier");
            // A bare type-first class field is VAL: one fixed slot and a
            // mutable referent. LET, CONST and FINAL retain distinct meanings.
            const bool implicit_val = !legacy_let && !literal_const &&
                !explicit_final && !val_alias;
            if (implicit_val) field.final_field = true;
            const bool mutable_referent = val_alias || implicit_val || explicit_mut;
            field.mutable_referent = mutable_referent;
            // A List/Vector field must not fall through to nested scalar
            // class storage. These compiler-owned collection types need
            // their own element layout, allocation and loan retirement ABI.
            // This is an unsupported-layout diagnostic, not a semantic
            // rejection of a well-typed borrow.
            if (token_.text == "List" || token_.text == "Vector")
                fail("E_NATIVE_COLLECTION_FIELD_UNSUPPORTED: List/Vector class field layout and projected loan lowering are not implemented; no IR emitted");
            if (mutable_referent && accept("Array")) {
                // 'mut Array<int>' is canonical: mut is the referent
                // capability, independent of whether the slot is final.
                require("<");
                if (accept("String") || accept("string")) field.array_element_type = ScalarType::String;
                else if (!accept("int")) field.array_record_class = type_identifier();
                require(">");
                field.int_array = true;
                field.name = identifier();
                if (!seen.insert(field.name).second)
                    fail("duplicate class field '" + field.name + "'");
                if (accept(";")) {
                    if (!field.final_field) fail("declaration-only collection field requires val or final");
                    field.constructor_argument = true;
                    result.fields.push_back(std::move(field));
                    continue;
                }
                if (!accept(":")) require("=");
                require("new"); require("Array");
                require("<");
                if (!field.array_record_class.empty()) {
                    if (type_identifier() != field.array_record_class) fail("array field constructor type mismatch");
                } else if (field.array_element_type == ScalarType::String) {
                    if (!accept("String")) require("string");
                } else require("int");
                require(">");
                require("(");
                const std::size_t initializer_end = token_.offset + token_.text.size();
                require(")");
                class_field_terminator(initializer_end);
            } else {
                if (token_.text == "Array") fail("native Array<int> field requires mut referent capability");
                if (token_.text != "Option" && token_.text != "Result" && token_.text != "int" && token_.text != "bool" && token_.text != "String" && token_.text != "string") {
                    if (!field.final_field || literal_const) fail("expected val or final for native nested class field");
                    field.class_name = type_identifier(); field.name = identifier();
                    if (!seen.insert(field.name).second) fail("duplicate class field '" + field.name + "'");
                    require(";"); field.constructor_argument = true;
                    result.fields.push_back(std::move(field)); continue;
                }
                if (token_.text == "Option" || token_.text == "Result") field.sum_type = type_identifier();
                field.scalar_type = accept("bool") ? ScalarType::Bool :
                    (accept("String") || accept("string")) ? ScalarType::String : ScalarType::I64;
                if (field.scalar_type == ScalarType::I64 && field.sum_type.empty()) require("int");
                field.name = identifier();
                if (!seen.insert(field.name).second)
                    fail("duplicate class field '" + field.name + "'");
                if (accept(";")) {
                    if (literal_const)
                        fail("const native field requires a literal initializer");
                    field.constructor_argument = true;
                    result.fields.push_back(std::move(field));
                    continue;
                }
                if (!accept(":") && !accept("="))
                    fail(field.final_field
                        ? "final class field requires declaration-site initializer"
                        : "class field requires declaration-site initializer");
                const std::size_t literal_end = token_.offset + token_.text.size();
                if (literal_const && token_.kind != Kind::Integer &&
                        !(field.scalar_type == ScalarType::Bool && (token_.text == "true" || token_.text == "false")))
                    fail("class field requires i64 literal initializer");
                auto initializer = expression();
                if (initializer->kind == Expression::Kind::Negate && initializer->left && initializer->left->kind == Expression::Kind::Integer) {
                    initializer->integer = -initializer->left->integer; initializer->left.reset(); initializer->kind = Expression::Kind::Integer;
                }
                if (literal_const && initializer->kind != Expression::Kind::Integer && initializer->kind != Expression::Kind::Boolean)
                    fail("class field requires i64 literal initializer");
                if (initializer->kind == Expression::Kind::Integer || initializer->kind == Expression::Kind::Boolean) {
                    field.initial = initializer->kind == Expression::Kind::Boolean ? (initializer->boolean ? 1 : 0) : initializer->integer;
                    class_field_terminator(literal_end);
                } else {
                    // General expression boundaries require explicit ';' in
                    // this limited native constructor slice.
                    require(";");
                }
                if (!native_constructor_scalar_tree(*initializer))
                    fail("native class field initializer requires pure scalar constructor parameters or integers");
                field.initializer_expression = std::move(initializer);
            }
            result.fields.push_back(std::move(field));
        }
        // Immutable declaration-only fields form a positional constructor.
        // Initializers use parameter slots, never uninitialized field storage.
        for (auto& field : result.fields) {
            if (!field.constructor_argument) continue;
            if (result.explicit_constructor)
                fail("declaration-only fields with explicit constructor require checked field-assignment lowering");
            result.constructor_parameters.push_back(field.name);
            result.constructor_parameter_types.push_back(field.scalar_type);
            field.initializer_expression = std::make_unique<Expression>();
            field.initializer_expression->kind = Expression::Kind::Variable;
            field.initializer_expression->name = field.name;
        }
        // Fieldless classes still have nominal identity and checked receiver loans.
        for (const auto& method : result.methods)
            if (seen.count(method.name)) fail("native field/method name collision requires explicit callable member resolution");
        std::unordered_set<std::string> allowed(
            result.constructor_parameters.begin(), result.constructor_parameters.end());
        for (const auto& field : result.fields) {
            if (!field.sum_type.empty() && result.explicit_constructor) fail("native sum field constructor requires checked nominal parameters");
            if (!field.class_name.empty() && result.explicit_constructor)
                fail("native nested owned class constructor requires checked parameter ownership");
            if (field.int_array && result.explicit_constructor &&
                    !checked_fresh_arrays.count(field.name))
                fail("native owned Array<int> constructor requires checked failure cleanup");
            if (!field.initializer_expression) continue;
            const bool literal_sum = !field.sum_type.empty() && field.initializer_expression->kind == Expression::Kind::SumConstruct &&
                std::all_of(field.initializer_expression->arguments.begin(), field.initializer_expression->arguments.end(), [](const auto& arg) {
                    return arg->kind == Expression::Kind::String || arg->kind == Expression::Kind::Integer || arg->kind == Expression::Kind::Boolean;
                });
            if (!result.explicit_constructor && !field.constructor_argument &&
                    !literal_sum && field.initializer_expression->kind != Expression::Kind::Integer &&
                    field.initializer_expression->kind != Expression::Kind::Boolean &&
                    field.initializer_expression->kind != Expression::Kind::String)
                fail("native nonliteral class field initializer requires explicit scalar constructor");
            validate_expression(*field.initializer_expression, allowed, {});
        }
        require("end");
        return result;
    }

    void class_field_terminator(std::size_t initializer_end) {
        if (accept(";")) return;
        if (token_.kind == Kind::End || token_.offset < initializer_end)
            fail("class field requires ';' or a line break");
        // Unlike expression statements, native class fields may omit ';'
        // only at a real lexical line boundary. A same-line next member is
        // never silently admitted by whitespace or comments alone.
        const auto gap = source_.substr(initializer_end, token_.offset - initializer_end);
        if (gap.find('\n') == std::string_view::npos &&
                gap.find('\r') == std::string_view::npos)
            fail("class field requires ';' or a line break");
    }

    std::int64_t integer_literal() {
        if (token_.kind != Kind::Integer) fail("expected integer literal");
        std::string digits(token_.text);
        if (digits.front() == '_' || digits.back() == '_' ||
                digits.find("__") != std::string::npos) fail("malformed integer separator");
        digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
        std::int64_t value = 0;
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size())
            fail("integer literal overflows signed 64-bit result");
        advance();
        return value;
    }

    std::int64_t signed_integer_literal() {
        const bool negative = accept("-");
        if (!negative) return integer_literal();
        if (token_.kind != Kind::Integer) fail("expected integer literal");

        std::string digits(token_.text);
        if (digits.front() == '_' || digits.back() == '_' ||
                digits.find("__") != std::string::npos) fail("malformed integer separator");
        digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());

        std::uint64_t magnitude = 0;
        const auto parsed = std::from_chars(
            digits.data(), digits.data() + digits.size(), magnitude);
        const std::uint64_t negative_limit = (std::uint64_t{1} << 63);
        if (parsed.ec != std::errc{} ||
                parsed.ptr != digits.data() + digits.size() ||
                magnitude > negative_limit)
            fail("integer literal overflows signed 64-bit result");
        advance();

        if (magnitude == negative_limit)
            return std::numeric_limits<std::int64_t>::min();
        return -static_cast<std::int64_t>(magnitude);
    }

    ScalarGenerator scalar_generator() {
        ScalarGenerator generator;
        generator.offset = token_.offset;
        generator.exported = accept("pub");
        if (accept("gen")) {
            require("*");
        } else if (accept("generator")) {
            if (!accept("*"))
                fail("bare native generator declaration requires 'generator*'; legacy 'generator' callable-kind syntax is not admitted in native generator v1");
        } else {
            fail("expected gen* generator declaration");
        }
        generator.name = identifier();
        if (types::protected_core_identity(generator.name))
            fail("E_PRELUDE_SPOOF: generator cannot replace compiler-owned core identity");
        require("(");
        if (!accept(")"))
            fail("native sync generator v1 is zero-argument");
        require(":");
        require("Iterator");
        require("<");
        require("int");
        require(">");
        require("{");
        while (!accept("}")) {
            if (token_.kind == Kind::End)
                fail("unterminated native generator body");
            if (accept("yield")) {
                ScalarGeneratorStep step;
                if (accept("*")) {
                    // The only safe native v1 delegate is a named generator
                    // defined in this same source file. No expressions,
                    // parameters, actor owners or foreign iterator handles.
                    step.delegate = true;
                    step.target = identifier();
                    require("(");
                    require(")");
                } else {
                    step.value = signed_integer_literal();
                }
                generator.steps.push_back(std::move(step));
                if (generator.steps.size() > 4096)
                    fail("native generator v1 exceeds 4096 yielded elements");
                require(";");
                continue;
            }
            if (accept_return_marker()) {
                if (!accept(";"))
                    fail("native generator return cannot carry a value; use yield");
                if (token_.text != "}")
                    fail("unreachable source after generator return");
                continue;
            }
            fail("native sync generator v1 admits only integer yield statements and bare return");
        }
        return generator;
    }

    // Resolve pure literal yield* delegation once, at compiler admission.
    // Since neither producer has captures, callbacks, awaits nor cleanup,
    // static inlining is observationally equivalent to pulling each child in
    // order. All other forms continue to fail closed in scalar_generator().
    static void resolve_scalar_generator_delegation(Program& program) {
        const std::size_t count = program.generators.size();
        std::unordered_map<std::string, std::size_t> names;
        for (std::size_t i = 0; i < count; ++i)
            names.emplace(program.generators[i].name, i);
        std::vector<unsigned char> state(count, 0);
        std::function<void(std::size_t)> resolve = [&](std::size_t index) {
            if (state[index] == 2) return;
            if (state[index] == 1)
                throw std::runtime_error("native generator yield* cycle at '" +
                    program.generators[index].name + "'");
            state[index] = 1;
            auto& generator = program.generators[index];
            std::vector<std::int64_t> result;
            for (const auto& step : generator.steps) {
                if (!step.delegate) {
                    if (result.size() >= 4096)
                        throw std::runtime_error("native generator v1 exceeds 4096 yielded elements");
                    result.push_back(step.value);
                    continue;
                }
                const auto target = names.find(step.target);
                if (target == names.end())
                    throw std::runtime_error("native generator yield* target is not a same-file literal generator: '" +
                        step.target + "'");
                resolve(target->second);
                const auto& child = program.generators[target->second].yields;
                if (child.size() > 4096 - result.size())
                    throw std::runtime_error("native generator v1 exceeds 4096 yielded elements after yield*");
                result.insert(result.end(), child.begin(), child.end());
            }
            generator.yields = std::move(result);
            state[index] = 2;
        };
        for (std::size_t i = 0; i < count; ++i) resolve(i);
    }

    CooperativeScalarLoop cooperative_scalar_loop() {
        // Explicitly narrow syntax avoids accidentally accepting unpinned
        // loans, exception cleanup, arbitrary calls or nonresumable CFG.
        CooperativeScalarLoop loop;
        loop.offset = token_.offset;
        require("suspend");
        if (token_.text == "gen" || token_.text == "generator")
            fail("native suspend gen* requires scheduler-owned async iterator continuation lowering");
        if (token_.text != "fnc") {
            fail("native suspends declaration requires suspension-aware borrow checking and LLVM continuation lowering");
        }
        require("fnc");
        loop.name = identifier();
        require("("); require(")");
        require_return_type_separator(); require("void");
        require("{");
        require("val");
        loop.variable = identifier();
        require(":"); require("int"); require("=");
        loop.initial = integer_literal();
        require(";");
        require("while"); require("("); require("true"); require(")");
        require("{");
        if (identifier() != loop.variable)
            fail("AOT continuation requires assignment to its sole frame-owned scalar");
        require("=");
        if (identifier() != loop.variable)
            fail("AOT continuation update must read its frame-owned scalar");
        require("+");
        if (integer_literal() != 1)
            fail("first AOT continuation supports only increment by one");
        require(";");
        require("}");
        require("}");
        return loop;
    }

    static std::string extension_function_name(const std::string& receiver,
                                               const std::string& method) {
        // Dollar is not a guest identifier character, so source cannot forge
        // or directly call this compiler-owned extension lowering slot.
        return "$mtd$" + receiver + "$" + method;
    }

    void parse_receiver_mtd(Program& program, bool exported) {
        // Legacy named-alias extensions remain supported but do not grant
        // class ownership or mutation. This canonical spelling is restricted
        // to an ordinary class already declared in this same source unit.
        if (peek_next().text != "(") {
            program.functions.push_back(extension_method(exported));
            return;
        }

        require("mtd");
        require("(");
        // Canonical AttoLang syntax is type-first: mtd (Foo self) method().
        // Keep self-first forms for the existing class-method migration.
        bool mutable_receiver = false;
        std::string owner;
        if (token_.text == "self" || token_.text == "mut") {
            mutable_receiver = accept("mut");
            require("self");
            require(":");
            owner = identifier();
        } else {
            owner = identifier();
            mutable_receiver = accept("mut");
            require("self");
        }
        require(")");
        parse_owned_method(program, exported, owner, mutable_receiver);
    }

    void parse_owned_method(Program& program, bool exported, const std::string& owner,
                            bool mutable_receiver) {
        auto found = std::find_if(program.classes.begin(), program.classes.end(),
            [&](const ClassDecl& cls) { return cls.name == owner; });
        if (found == program.classes.end()) {
            // An already defined actor's state is sealed, even when the same
            // source also forward-declares it: check that first.
            const bool actor_target = std::any_of(program.actors.begin(), program.actors.end(),
                [&](const ActorDecl& actor) { return actor.name == owner; });
            if (actor_target)
                fail("NATIVE_MTD_ACTOR_STATE_SEALED: external receiver methods cannot extend an already defined actor's sealed state");
            // A declaration-only actor with type-first methods is valid
            // AttoLang, but cannot yet be represented by native on_message
            // class slots. Reject for missing backend lowering, not grammar.
            if (actor_forwards_.count(owner))
                fail("NATIVE_ACTOR_MTD_BACKEND_UNSUPPORTED: declaration-only actor receiver needs typed mailbox method lowering");
            fail("NATIVE_MTD_LOCAL_CLASS_REQUIRED: typed receiver must name an already declared ordinary local class");
        }
        const bool prior_active = external_class_receiver_active_;
        const bool prior_mutable = external_class_receiver_mutable_;
        external_class_receiver_active_ = true;
        external_class_receiver_mutable_ = mutable_receiver;
        Function method = function(owner, exported);
        external_class_receiver_active_ = prior_active;
        external_class_receiver_mutable_ = prior_mutable;
        const std::string name = method.name.substr(owner.size() + 1);
        // A declaration outside the nominal class is never an alternate
        // constructor or actor/lifecycle authority.
        if (name == "new" || name == "constructor" ||
            name == "init" || name == "on_start")
            fail("NATIVE_MTD_RESERVED_MEMBER: external receiver methods cannot be constructors, factories or lifecycle hooks");
        ClassMethod signature;
        signature.name = method.name.substr(owner.size() + 1);
        signature.arity = native_source_value_arity(method.parameters.size(), true);
        signature.public_member = exported;
        signature.mutable_receiver =
            method.parameters.front().mode == Parameter::Mode::BorrowMut;
        for (const auto& prior : found->methods)
            if (prior.name == signature.name && prior.arity == signature.arity)
                fail("NATIVE_MTD_DUPLICATE_SLOT: duplicate receiver method name/arity");
        found->methods.push_back(std::move(signature));
        methods_.push_back(std::move(method));
    }

    Function extension_method(bool exported) {
        extension_offset_ = token_.offset;
        require("mtd");
        extension_method_name_ = identifier();
        if (extension_method_name_ == "init" || extension_method_name_ == "main")
            fail("EXTENSION_RESERVED_NAME: extension method cannot use a reserved lifecycle or entrypoint name");
        require("on");
        if (token_.text == "int" || token_.text == "bool")
            fail("EXTENSION_RECEIVER_REQUIRES_NAMED_ALIAS: primitive receivers are not extension identities");
        extension_receiver_alias_ = identifier();
        if (!scalar_alias_targets_.count(extension_receiver_alias_)) {
            if (type_only_nominals_.count(extension_receiver_alias_))
                fail("EXTENSION_RECEIVER_KIND: extension receiver must be a scalar type alias");
            fail("EXTENSION_RECEIVER_UNKNOWN: extension receiver must name a declared scalar type alias");
        }
        extension_header_active_ = true;
        Function value = function();
        extension_header_active_ = false;
        value.exported = false;
        const std::size_t explicit_arity = value.parameters.empty()
            ? 0 : value.parameters.size() - 1;
        auto& slots = extension_methods_[extension_receiver_alias_][extension_method_name_];
        if (!slots.insert(explicit_arity).second)
            fail("EXTENSION_DUPLICATE_SLOT: duplicate receiver/method/arity");
        if (exported) extension_public_slots_.insert(
            extension_receiver_alias_ + "$" + extension_method_name_ + "$" +
            std::to_string(explicit_arity));
        return value;
    }

    // Restricted immutable literal aggregate slice. All stored fields have
    // static scalar types; only projections enter the existing checked AST.
    // No object layout, runtime type identity, escape or aggregate ABI.
    struct NamedAggregate;
    struct NamedAggregateField {
        std::string name;
        bool is_bool;
        std::int64_t value;
        bool is_unit = false;
        std::shared_ptr<const NamedAggregate> nested{};
    };
    struct NamedAggregate {
        std::string wrapper;
        std::vector<NamedAggregateField> fields;
    };
    using NamedAggregateMap = std::unordered_map<std::string, NamedAggregate>;
    NamedAggregateMap named_aggregate_locals_;
    // Only established literal constexpr bindings in the restricted
    // aggregate-only main profile. Never consult mutable/runtime locals.
    std::unordered_map<std::string, NamedAggregateField> named_aggregate_scalars_;
    static bool named_aggregate_wrapper(std::string_view word) {
        return word == "Record" || word == "Tuple" || word == "struct" || word == "Unit";
    }
    bool named_aggregate_ahead_at(const Token& current, Lexer look) {
        if (current.kind != Kind::Identifier || current.text != "const") return false;
        const auto first = look.next();
        // Do not hijack nonempty or generic Map declarations from other
        // frontend profiles. Only the bare, empty built-in Map enters here.
        if (first.kind == Kind::Identifier && first.text == "Map") {
            const auto name = look.next(), eq = look.next(), open = look.next(), close = look.next();
            return name.kind == Kind::Identifier && eq.kind == Kind::Symbol && eq.text == "=" &&
                open.kind == Kind::Symbol && open.text == "{" && close.kind == Kind::Symbol && close.text == "}";
        }
        const bool explicit_wrapper = first.kind == Kind::Identifier && named_aggregate_wrapper(first.text);
        if (explicit_wrapper) {
            const auto next = look.next();
            return next.text == "<" ||
                (next.kind == Kind::Identifier && look.next().text == "=");
        }
        // Recognize explicit products and Unit before ordinary scalar grouping.
        if (first.kind != Kind::Identifier || reserved(first.text)) return false;
        const auto eq = look.next(), open = look.next(), next = look.next();
        if (eq.kind != Kind::Symbol || eq.text != "=" || open.kind != Kind::Symbol)
            return false;
        if (open.text == ".(" || open.text == ".{") return true;
        if (open.text == "{") {
            if (next.kind == Kind::Symbol)
                return next.text == "}" || next.text == "|" || next.text == "||" || next.text == ":";
            const auto separator = look.next();
            return (next.kind == Kind::Identifier || next.kind == Kind::String) &&
                separator.kind == Kind::Symbol && (separator.text == "=" || separator.text == ":");
        }
        if (open.text != "(") return false;
        if (next.kind == Kind::Symbol)
            return next.text == ")" || next.text == "." || next.text == "|" || next.text == "||" || next.text == ":";
        const auto separator = look.next();
        return (next.kind == Kind::Identifier || next.kind == Kind::String) &&
            separator.kind == Kind::Symbol && (separator.text == "=" || separator.text == ":");
    }
    bool named_aggregate_ahead() { return named_aggregate_ahead_at(token_, lexer_); }

    // Speculate only on a fixed literal grammar using a copied lexer. The
    // normal scalar path is untouched if no subsequent aggregate is found.
    bool aggregate_scalar_prefix_at(const Token& current, Lexer& look, Token& next) {
        if (current.kind != Kind::Identifier || current.text != "const") return false;
        auto name = look.next();
        if (name.kind == Kind::Identifier && (name.text == "int" || name.text == "bool"))
            name = look.next();
        if (name.kind != Kind::Identifier || reserved(name.text)) return false;
        const auto eq = look.next();
        if (eq.kind != Kind::Symbol || eq.text != "=") return false;
        auto literal = look.next();
        if (literal.kind == Kind::Symbol && literal.text == "-") {
            literal = look.next();
            if (literal.kind != Kind::Integer) return false;
        } else if (literal.kind != Kind::Integer &&
                   !(literal.kind == Kind::Identifier && (literal.text == "true" || literal.text == "false")))
            return false;
        const auto semi = look.next();
        if (semi.kind != Kind::Symbol || semi.text != ";") return false;
        next = look.next();
        return true;
    }
    bool aggregate_scalar_prefix_ahead() {
        Lexer look = lexer_;
        Token next = token_;
        return aggregate_scalar_prefix_at(token_, look, next);
    }
    bool aggregate_profile_ahead() {
        if (named_aggregate_ahead()) return true;
        Lexer look = lexer_;
        Token current = token_;
        for (unsigned i = 0; i < 64; ++i) {
            Token next = current;
            if (!aggregate_scalar_prefix_at(current, look, next)) return false;
            current = next;
            if (named_aggregate_ahead_at(current, look)) return true;
        }
        return false;
    }
    void parse_aggregate_scalar_prefix(const NamedAggregateMap& aliases) {
        require("const");
        const bool typed_int = token_.kind == Kind::Identifier && token_.text == "int";
        const bool typed_bool = token_.kind == Kind::Identifier && token_.text == "bool";
        if (typed_int || typed_bool) advance();
        const auto name = named_aggregate_identifier();
        if (aliases.count(name) || named_aggregate_scalars_.count(name) || named_aggregate_locals_.count(name) ||
            named_aggregate_scalars_.size() + named_aggregate_locals_.size() >= 64)
            fail("duplicate aggregate local or aggregate budget exceeded");
        require("=");
        const bool is_bool = token_.kind == Kind::Identifier && (token_.text == "true" || token_.text == "false");
        if ((typed_int && is_bool) || (typed_bool && !is_bool))
            fail("E_TYPE_MISMATCH: scalar constexpr binding");
        std::int64_t value;
        if (is_bool) { value = token_.text == "true" ? 1 : 0; advance(); }
        else value = signed_integer_literal();
        require(";");
        named_aggregate_scalars_.emplace(name, NamedAggregateField{name,is_bool,value});
    }
    std::string named_aggregate_identifier() {
        if (token_.kind != Kind::Identifier || token_.text.size() > 128 ||
                reserved(token_.text) || token_.text == "infer" ||
                named_aggregate_wrapper(token_.text))
            fail("E_TYPE_NAME: invalid aggregate identifier");
        for (const auto& type : types::kCoreTypeRegistry)
            if (type.name == token_.text)
                fail("E_TYPE_NAME: reserved aggregate identifier");
        return identifier();
    }
    static const NamedAggregateField* named_aggregate_field(
            const NamedAggregate& row, std::string_view key) {
        for (const auto& field : row.fields)
            if (field.name == key) return &field;
        return nullptr;
    }
    static bool same_named_aggregate_shape(const NamedAggregate& a, const NamedAggregate& b) {
        if (a.wrapper != b.wrapper || a.fields.size() != b.fields.size()) return false;
        for (const auto& field : a.fields) {
            const auto* other = named_aggregate_field(b, field.name);
            if (!other || field.is_bool != other->is_bool || field.is_unit != other->is_unit ||
                static_cast<bool>(field.nested) != static_cast<bool>(other->nested)) return false;
            if (field.nested && !same_named_aggregate_shape(*field.nested, *other->nested)) return false;
        }
        return true;
    }
    // Bound the unfolded tree, not merely the number of distinct shared
    // nodes. Repeated captures otherwise turn shape comparison into an
    // exponential walk over a small constexpr DAG.
    void check_named_aggregate_budget(const NamedAggregate& row, unsigned depth,
                                      unsigned& remaining) {
        if (depth >= 24 || remaining == 0)
            fail("E_AGGREGATE_DEPTH: captured product expansion limit");
        --remaining;
        for (const auto& field : row.fields) {
            if (remaining == 0)
                fail("E_AGGREGATE_DEPTH: captured product expansion limit");
            --remaining;
            if (field.nested) check_named_aggregate_budget(*field.nested, depth + 1, remaining);
        }
    }
    // The constexpr metadata lane has no aggregate ABI or nominal conversion.
    // Whole-value capture may only reuse the closed immutable kinds already
    // represented by this lane; preserve each wrapper and its existing shape.
    bool constexpr_record_field_kind(const NamedAggregate& row) {
        return row.wrapper == "Record" || row.wrapper == "Tuple" ||
               row.wrapper == "Map" || row.wrapper == "Unit";
    }
    NamedAggregateField captured_product_field(std::string key,
            const NamedAggregate& row, unsigned depth) {
        if (!constexpr_record_field_kind(row))
            fail("E_RECORD_CAPTURE: unsupported constexpr product kind");
        if (row.wrapper == "Unit") return {std::move(key), false, 0, true, {}};
        unsigned remaining = 4096;
        check_named_aggregate_budget(row, depth + 1, remaining);
        return {std::move(key), false, 0, false,
            std::make_shared<const NamedAggregate>(row)};
    }
    void parse_named_aggregate(NamedAggregateMap& aliases) {
        require("const");
        const bool explicit_wrapper = token_.kind == Kind::Identifier &&
            (named_aggregate_wrapper(token_.text) || token_.text == "Map");
        NamedAggregate row{explicit_wrapper ? std::string(token_.text) : "Unit", {}};
        if (explicit_wrapper) {
            const auto name = row.wrapper;
            if (defined_type_aliases_.count(name) || scalar_alias_targets_.count(name) ||
                    forwards_.count(name) || type_only_nominals_.count(name))
                fail("E_AGGREGATE_KIND: shadowed aggregate wrapper");
            advance();
        }
        bool introduce = false;
        std::string alias;
        const NamedAggregate* expected = nullptr;
        if (token_.kind == Kind::Symbol && accept("<")) {
            introduce = token_.kind == Kind::Identifier && accept("infer");
            alias = named_aggregate_identifier();
            if (token_.kind != Kind::Symbol) fail("expected aggregate type delimiter");
            require(">");
            auto found = aliases.find(alias);
            if (introduce) {
                if (found != aliases.end() || named_aggregate_scalars_.count(alias) ||
                        named_aggregate_locals_.count(alias) || defined_type_aliases_.count(alias) ||
                        scalar_alias_targets_.count(alias) || forwards_.count(alias) ||
                        type_only_nominals_.count(alias))
                    fail("E_DUPLICATE_TYPE: inferred aggregate name already declared");
            } else {
                if (found == aliases.end())
                    fail("E_UNKNOWN_TYPE: unknown named aggregate alias");
                expected = &found->second;
                if (expected->wrapper != row.wrapper)
                    fail("E_AGGREGATE_KIND: mismatched aggregate wrapper");
            }
        }
        const auto local = named_aggregate_identifier();
        if (aliases.count(local) || (introduce && alias == local) ||
            named_aggregate_locals_.count(local) || named_aggregate_scalars_.count(local) ||
            named_aggregate_locals_.size() + named_aggregate_scalars_.size() >= 64)
            fail("duplicate aggregate local or aggregate budget exceeded");
        if (token_.kind != Kind::Symbol) fail("expected aggregate initializer delimiter");
        require("=");
        row = parse_named_aggregate_value(std::move(row), explicit_wrapper, expected, 0);
        if (token_.kind != Kind::Symbol) fail("expected aggregate delimiter ;");
        require(";");
        if (introduce) aliases.emplace(alias, row);
        named_aggregate_locals_.emplace(local, std::move(row));
    }
    // Closed, immutable compiler metadata. No runtime aggregate allocation.
    // Expected member shapes are supplied only by an already resolved alias.
    NamedAggregate parse_named_aggregate_value(NamedAggregate row, bool explicit_wrapper,
                                                const NamedAggregate* expected, unsigned depth) {
        if (depth >= 24) fail("E_AGGREGATE_DEPTH: nested product depth limit");
        // Punctuation must be an actual symbol token, never quoted text.
        auto sym = [&](std::string_view s) { return token_.kind == Kind::Symbol && token_.text == s; };
        auto take_sym = [&](std::string_view s) {
            if (!sym(s)) return false;
            advance(); return true;
        };
        auto need_sym = [&](std::string_view s) {
            if (!take_sym(s)) fail("expected aggregate delimiter " + std::string(s));
        };
        if (!explicit_wrapper) {
            const auto next = peek_next();
            const bool empty_parens = sym("(") && next.kind == Kind::Symbol && next.text == ")";
            const bool empty_braces = sym("{") && next.kind == Kind::Symbol && next.text == "}";
            const bool empty_brackets = sym("[") && next.kind == Kind::Symbol && next.text == "]";
            if (expected && expected->fields.empty() &&
                    ((expected->wrapper == "Record" && (empty_parens || empty_braces)) ||
                     (expected->wrapper == "Tuple" && (empty_parens || empty_brackets)))) {
                row.wrapper = expected->wrapper;
                advance(); advance();
                return row;
            }
            if (sym("{")) {
                row.wrapper = empty_braces ? "Map" : "Record";
            } else if (sym(".{")) row.wrapper = "Record";
            else if (sym(".(")) row.wrapper = "Tuple";
            else if (sym("(")) {
                if (next.kind == Kind::Symbol && (next.text == "|" || next.text == "||"))
                    row.wrapper = "Tuple";
                else if (next.kind == Kind::Identifier || next.kind == Kind::String ||
                         (next.kind == Kind::Symbol && next.text == ":"))
                    row.wrapper = "Record";
            }
        }
        if (row.wrapper == "Map") {
            need_sym("{"); need_sym("}");
            return row;
        }
        if (row.wrapper == "Unit") {
            need_sym("("); take_sym("."); need_sym(")");
            return row;
        }
        const bool brace = row.wrapper == "struct" ||
            (row.wrapper == "Record" && sym("{"));
        std::string_view close = brace ? "}" : ")";
        std::string_view outer_close;
        bool explicit_tuple = false, empty_bars = false, record_marker = false;
        if (sym(".(") || sym(".{")) {
            const bool tuple = sym(".(");
            if (row.wrapper != (tuple ? "Tuple" : "Record"))
                fail("E_AGGREGATE_KIND: explicit dot aggregate kind mismatch");
            advance();
            explicit_tuple = tuple;
            close = tuple ? ")" : "}";
        } else if (row.wrapper == "Tuple") {
            if (take_sym("(")) {
                if (take_sym("||")) { empty_bars = true; explicit_tuple = true; outer_close = ")"; }
                else if (take_sym("|")) { explicit_tuple = true; close = "|"; outer_close = ")"; }
                else if (explicit_wrapper && take_sym("[")) { close = "]"; outer_close = ")"; }
            } else if (explicit_wrapper && take_sym("[")) close = "]";
            else if (explicit_wrapper && take_sym("||")) empty_bars = true;
            else if (explicit_wrapper && take_sym("|")) close = "|";
            else fail("E_TUPLE_CONTEXT: expected tuple literal");
            if (!explicit_wrapper && !explicit_tuple)
                fail("E_TUPLE_CONTEXT: anonymous tuple requires (|...|)");
        } else {
            need_sym(brace ? "{" : "(");
            if (row.wrapper == "Record" && sym(":")) {
                const auto next = peek_next();
                if (next.kind == Kind::Symbol && (next.text == "," || next.text == close)) {
                    advance();
                    record_marker = true;
                    if (take_sym(",") && sym(close))
                        fail(brace ? "E_LITERAL_KIND: empty marked Record uses {:}" :
                                     "E_LITERAL_KIND: empty marked Record uses (:)");
                }
            }
            if (row.wrapper == "Record" && brace && !record_marker) {
                if (take_sym("||")) { empty_bars = true; outer_close = "}"; }
                else if (take_sym("|")) { close = "|"; outer_close = "}"; }
            }
        }
        if (row.wrapper == "struct" && sym(close))
            fail("E_EMPTY_AGGREGATE: empty Struct not admitted");
        while (!empty_bars && !sym(close)) {
            if (row.fields.size() >= 64) fail("aggregate field budget exceeded");
            std::string key;
            const bool capture = row.wrapper == "Record" && take_sym(":");
            const auto following = peek_next();
            const bool bare_capture = record_marker && token_.kind == Kind::Identifier &&
                following.kind == Kind::Symbol && (following.text == "," || following.text == close);
            if ((capture || bare_capture) && token_.kind != Kind::Identifier)
                fail("E_RECORD_CAPTURE: expected lexical identifier");
            const bool quoted = token_.kind == Kind::String;
            if (row.wrapper == "Tuple") key = std::to_string(row.fields.size());
            else if (row.wrapper == "Record" && quoted) {
                // Bounded plain double-quoted identifier subset; no escape
                // decoding or dynamic/computed names in this scalar profile.
                const auto label = token_.text;
                if (token_.offset >= source_.size() || source_[token_.offset] != '"' ||
                    label.empty() || label.size() > 128 ||
                    !(frontend::portable_name_start(static_cast<unsigned char>(label.front()))) ||
                    reserved(label) || label == "infer" || named_aggregate_wrapper(label))
                    fail("E_RECORD_LABEL: invalid static quoted field name");
                for (const auto ch : label)
                    if (static_cast<unsigned char>(ch) >= 128 ||
                        !frontend::portable_name_part(static_cast<unsigned char>(ch)))
                        fail("E_RECORD_LABEL: plain ASCII identifier required");
                for (const auto& type : types::kCoreTypeRegistry)
                    if (type.name == label) fail("E_RECORD_LABEL: reserved field name");
                key = std::string(label); advance();
            } else key = named_aggregate_identifier();
            if (named_aggregate_field(row, key))
                fail("E_DUPLICATE_FIELD: duplicate aggregate field");
            if (capture || bare_capture) {
                const auto binding = named_aggregate_scalars_.find(key);
                if (binding != named_aggregate_scalars_.end()) {
                    row.fields.push_back(binding->second);
                } else {
                    const auto aggregate = named_aggregate_locals_.find(key);
                    if (aggregate == named_aggregate_locals_.end() ||
                            !constexpr_record_field_kind(aggregate->second))
                        fail("E_RECORD_CAPTURE: requires initialized constexpr scalar or closed product");
                    row.fields.push_back(captured_product_field(key, aggregate->second, depth));
                }
                if (!take_sym(",")) break;
                continue;
            }
            if (row.wrapper == "Record") {
                if (quoted || !take_sym(":")) {
                    need_sym("=");
                    if (sym(">")) fail("expected aggregate delimiter: fat arrow is not a Record field separator");
                }
            } else if (row.wrapper == "struct") need_sym(":");
            // A checked scalar name on an explicit RHS is equivalent to a
            // capture, but the destination field keeps its own label.
            if (row.wrapper == "Record" && token_.kind == Kind::Identifier) {
                const auto bound = named_aggregate_scalars_.find(std::string(token_.text));
                if (bound != named_aggregate_scalars_.end()) {
                    auto field = bound->second;
                    field.name = key;
                    advance();
                    row.fields.push_back(std::move(field));
                    if (!take_sym(",")) break;
                    continue;
                }
                const auto aggregate = named_aggregate_locals_.find(std::string(token_.text));
                if (aggregate != named_aggregate_locals_.end() &&
                        constexpr_record_field_kind(aggregate->second)) {
                    row.fields.push_back(captured_product_field(key, aggregate->second, depth));
                    advance();
                    if (!take_sym(",")) break;
                    continue;
                }
            }
            bool is_unit = false;
            std::shared_ptr<const NamedAggregate> nested;
            if (row.wrapper == "Tuple" && explicit_tuple && sym(".")) {
                advance();
                if (!sym(",") && !sym(close))
                    fail("E_UNIT_SLOT: period must occupy a complete tuple element");
                is_unit = true;
            } else if (row.wrapper != "struct" &&
                    (sym("(") || sym("{") || sym(".(") || sym(".{") || sym("["))) {
                const auto next = peek_next();
                const auto* expected_field = expected ? named_aggregate_field(*expected, key) : nullptr;
                const auto* expected_nested = expected_field && expected_field->nested ? expected_field->nested.get() : nullptr;
                if (sym("(") && next.kind == Kind::Symbol && next.text == ".") {
                    need_sym("("); need_sym("."); need_sym(")");
                    is_unit = true;
                } else if (sym("(") && next.kind == Kind::Symbol && next.text == ")" &&
                        (!expected_nested || !expected_nested->fields.empty() ||
                         (expected_nested->wrapper != "Record" && expected_nested->wrapper != "Tuple"))) {
                    need_sym("("); need_sym(")");
                    is_unit = true;
                } else {
                    if (sym("[")) {
                        if (!expected_nested || expected_nested->wrapper != "Tuple" ||
                            !expected_nested->fields.empty() || next.kind != Kind::Symbol || next.text != "]")
                            fail("E_TYPE_INFER_AMBIGUOUS: Array lowering not admitted in this native profile");
                    }
                    // Require a local named-field prefix for ordinary nonempty
                    // parenthesized Records, not grouping or nested '='.
                    if (sym("(") && (next.kind == Kind::Identifier || next.kind == Kind::String)) {
                        Lexer look = lexer_; (void)look.next(); const auto sep = look.next();
                        if (sep.kind != Kind::Symbol || (sep.text != "=" && sep.text != ":"))
                            fail("E_TYPE_INFER_AMBIGUOUS: nested Record needs a named field");
                    } else if (sym("(") && next.kind != Kind::Symbol) {
                        fail("E_TYPE_INFER_AMBIGUOUS: nested scalar grouping not admitted");
                    } else if (sym("(") && next.kind == Kind::Symbol &&
                            next.text != ")" && next.text != "|" && next.text != "||" && next.text != ":") {
                        fail("E_TYPE_INFER_AMBIGUOUS: invalid nested product opener");
                    }
                    auto child = parse_named_aggregate_value(NamedAggregate{"Unit", {}}, false, expected_nested, depth + 1);
                    nested = std::make_shared<const NamedAggregate>(std::move(child));
                }
            }
            const bool is_bool = !is_unit && !nested && token_.kind == Kind::Identifier &&
                (token_.text == "true" || token_.text == "false");
            std::int64_t n = 0;
            if (is_bool) { n = token_.text == "true" ? 1 : 0; advance(); }
            else if (!is_unit && !nested) {
                if (token_.kind != Kind::Integer && !sym("-"))
                    fail("E_TYPE_INFER_AMBIGUOUS: expected literal int or bool or explicit Unit");
                n = signed_integer_literal();
            }
            row.fields.push_back({key, is_bool, n, is_unit, std::move(nested)});
            if (!take_sym(",")) break;
        }
        if (!empty_bars) need_sym(close);
        if (!outer_close.empty()) need_sym(outer_close);
        unsigned remaining = 4096;
        check_named_aggregate_budget(row, depth, remaining);
        if (expected && !same_named_aggregate_shape(*expected, row))
            fail("E_TYPE_MISMATCH: aggregate field count, type or name");
        return row;
    }
    std::unique_ptr<Expression> named_aggregate_projection() {
        const auto offset = token_.offset;
        const auto* row = &named_aggregate_locals_.at(std::string(token_.text));
        advance();
        const NamedAggregateField* field = nullptr;
        for (;;) {
            if (row->wrapper == "Unit")
                fail("E_UNIT_VALUE_UNSUPPORTED: no scalar projection or Unit ABI");
            if (row->wrapper == "Map") {
                if (token_.kind != Kind::Symbol || !accept(".") ||
                    token_.kind != Kind::Identifier || !accept("size") ||
                    token_.kind != Kind::Symbol || !accept("(") ||
                    token_.kind != Kind::Symbol || !accept(")"))
                    fail("E_EMPTY_MAP_PROFILE: only size() on closed empty Map");
                auto result = make_expression(Expression::Kind::Integer, offset);
                result->integer = 0;
                return result;
            }
            std::string key;
            if (row->wrapper == "Tuple") {
                require("[");
                if (token_.kind != Kind::Integer) fail("tuple index must be a nonnegative literal");
                key = std::to_string(integer_literal());
                require("]");
            } else {
                require(".");
                key = named_aggregate_identifier();
            }
            field = named_aggregate_field(*row, key);
            if (!field) fail("E_NO_FIELD: unknown aggregate field or tuple index");
            if (!field->nested) break;
            row = field->nested.get();
        }
        if (field->is_unit) fail("E_UNIT_VALUE_UNSUPPORTED: Unit cannot be emitted as int");
        auto result = make_expression(field->is_bool ? Expression::Kind::Boolean :
                                                      Expression::Kind::Integer, offset);
        if (field->is_bool) result->boolean = field->value != 0;
        else result->integer = field->value;
        return result;
    }

    // This bounded prefix profile recognizes only existing scalar result
    // ABIs. Lookahead is declaration-local; it never retokenizes '<'/'-'.
    static bool scalar_prefix_type(Token t) {
        return t.kind == Kind::Identifier &&
            (t.text == "int" || t.text == "bool" || t.text == "boolean" || t.text == "void");
    }

    static bool scalar_return_prefix_ahead(Token first, Lexer rest) {
        const bool wrapped = first.kind == Kind::Symbol && first.text == "<";
        if (wrapped) {
            if (!scalar_prefix_type(rest.next())) return false;
            const auto close = rest.next();
            if (close.kind != Kind::Symbol || close.text != ">") return false;
        } else if (!scalar_prefix_type(first)) {
            return false;
        }
        auto next = rest.next();
        if (next.kind == Kind::Symbol && next.text == "<") {
            const auto minus = rest.next();
            if (minus.kind != Kind::Symbol || minus.text != "-" ||
                    minus.offset != next.offset + next.text.size()) return false;
            next = rest.next();
        } else if (next.kind == Kind::Symbol && next.text == "•") {
            next = rest.next();
        } else if (!wrapped) {
            return false;
        }
        if (next.kind != Kind::Identifier || (reserved(next.text) && next.text != "pattern"))
            return false;
        const auto open = rest.next();
        return open.kind == Kind::Symbol && open.text == "(";
    }

    bool scalar_return_prefix_ahead() const {
        return scalar_return_prefix_ahead(token_, lexer_);
    }

    void consume_scalar_return_prefix(Function& value) {
        const bool wrapped = accept("<");
        if (!scalar_prefix_type(token_)) fail("native return prefix requires a supported scalar type");
        value.returns_void = accept("void");
        if (!value.returns_void) {
            if (accept("int")) value.return_type = ScalarType::I64;
            else if (accept_boolean_type()) value.return_type = ScalarType::Bool;
            else fail("native return prefix requires int, bool or void");
        }
        if (wrapped) require(">");
        if (token_.kind == Kind::Symbol && token_.text == "<") {
            const auto offset = token_.offset;
            advance();
            if (token_.kind != Kind::Symbol || token_.text != "-" ||
                    token_.offset != offset + 1)
                fail("native return prefix requires contiguous '<-'");
            advance();
        } else if (token_.kind == Kind::Symbol && accept("•")) {
            // At most one separator; the ordinary name parser follows.
        } else if (!wrapped) {
            fail("native bare return prefix requires '<-' or '•'");
        }
    }

    Function function(std::string owner = {}, bool visible = false) {
        struct Restore { std::string& target; std::string prior; ~Restore() { target = std::move(prior); } } restore{method_scope_, method_scope_};
        method_scope_ = owner;
        struct RestoreReceivers { std::unordered_set<std::string>& target; std::unordered_set<std::string> prior; ~RestoreReceivers() { target = std::move(prior); } } restore_receivers{class_receivers_, std::move(class_receivers_)};
        class_receivers_.clear();
        struct RestoreBoxReceivers {
            std::unordered_set<std::string>& target;
            std::unordered_set<std::string> prior;
            ~RestoreBoxReceivers() { target = std::move(prior); }
        } restore_boxes{box_receivers_, std::move(box_receivers_)};
        box_receivers_.clear();
        struct RestoreClassLocals {
            std::unordered_map<std::string, std::string>& locals;
            std::unordered_map<std::string, std::string> saved;
            ~RestoreClassLocals() { locals = std::move(saved); }
        } restore_class_locals{class_literal_locals_, std::move(class_literal_locals_)};
        class_literal_locals_.clear();
        Function value;
        bool prefix_result = false;
        value.method_owner = owner;
        const bool alias_extension = extension_header_active_;
        value.offset = alias_extension ? extension_offset_ : token_.offset;
        if (alias_extension) {
            if (!owner.empty())
                fail("extension method cannot also be a class method");
            value.exported = false;
            value.name = extension_function_name(
                extension_receiver_alias_, extension_method_name_);
        } else {
            if (owner.empty()) {
                const bool inline_public = accept("pub");
                if (visible && inline_public) fail("duplicate pub modifier");
                value.exported = visible || inline_public;
            } else {
                value.exported = visible;
            }
        const bool source_async = owner.empty() && accept("async");
        // A foreign declaration has no Atto body. Never treat its source
        // spelling as a freely chosen native linker symbol.
        value.foreign_import = owner.empty() && accept("extern");
        if (value.foreign_import && source_async)
            fail("async extern FFI is unsupported until a real scheduler-owned foreign continuation exists");
        if (value.foreign_import && value.exported)
            fail("foreign FFI declaration must remain private");
        value.async_source_i64 = source_async;
        if (token_.text == "structural")
            fail("native structural callable requires verified shape constraints and ABI lowering");
        if (token_.text == "pure") {
            fail("native pure modifier awaits transitive observable-effect verification");
        }
        if (exceptional_control(token_.text))
            fail("native exception/control effect unsupported");
        if (token_.text == "gpu" || token_.text == "cpu" || token_.text == "quantum") {
            fail("native execution domain lowering unsupported");
        }
        if (token_.text == "suspends" || token_.text == "susp" || token_.text == "suspend") {
            Lexer lookahead = lexer_;
            if (lookahead.next().text == "critical")
                fail("E_CRITICAL_SUSPENDS_DECL: native critical body cannot suspend");
        }
        if (token_.text == "suspends" || token_.text == "susp") {
            // Closed root only: lower directly to the existing checked
            // one-producer/one-observer scheduler ABI, never actor or FFI.
            if (!owner.empty() || source_async || value.foreign_import || !value.exported)
                fail("native suspends declaration requires suspension-aware borrow checking and LLVM continuation lowering");
            advance();
            require("fnc"); require("main"); value.name = "main";
            require("("); require(")"); require(":"); require("int"); require("{");
            const auto binding = token_.text;
            if (binding != "val" && binding != "let" && binding != "const")
                fail("E_UNSUPPORTED: closed root requires a typed TaskFuture or Future binding");
            advance();
            const bool principal = token_.text == "TaskFuture";
            if (!principal && token_.text != "Future")
                fail("E_UNSUPPORTED: closed root requires TaskFuture<int> or Future<int>");
            if (binding == "const") fail("E_CONST: runtime task handle cannot be constant");
            advance(); require("<"); require("int"); require(">");
            SourceTaskI64Binding task;
            task.offset = token_.offset;
            task.name = identifier();
            require("="); require("task"); require("<"); require("int"); require(">");
            require("{"); require_return_marker(); task.result = expression();
            require(";"); require("}"); require(";");
            if (!native_capture_free_task_tree(*task.result))
                fail("native Task<int> v1 producer must be capture-free and scalar");
            // Parse a bounded second-observation diagnostic path; it never
            // returns an executable AST or creates a second observer.
            if (token_.text == "val" || token_.text == "let") {
                advance(); require("int");
                const auto local = identifier();
                if (local == task.name) fail("Task await result cannot shadow its Task binding");
                require("="); require("await");
                if (identifier() != task.name) fail("E_UNSUPPORTED: unknown Task observer");
                require(";"); require_return_marker();
                if (token_.text == local) { advance(); require("+"); }
                require("await");
                if (identifier() != task.name) fail("E_UNSUPPORTED: unknown Task observer");
                require(";"); require("}");
                fail("E_TASK_RESULT_CONSUMED: Task result cannot be observed twice");
            }
            require_return_marker(); require("await");
            if (identifier() != task.name) fail("E_UNSUPPORTED: unknown Task observer");
            require(";"); require("}");
            task.awaited = true;
            LocalBinding joined;
            joined.offset = task.offset;
            joined.name = "$closed_task_result";
            joined.task_await_name = task.name;
            value.locals.push_back(std::move(joined));
            value.result = make_expression(Expression::Kind::Variable, task.offset);
            value.result->name = "$closed_task_result";
            value.source_tasks.push_back(std::move(task));
            return value;
        }
        if (token_.text == "suspend") {
            fail("native suspends declaration requires suspension-aware borrow checking and LLVM continuation lowering");
        }
        // Check compound READ/WRITE modes before handling legacy critical,
        // otherwise declaration parsing could report WRITE-only semantics.
        if (at_unsupported_critical_mode()) {
            fail("native reader/writer critical declaration requires compiler-checked RW gate and scheduler-owned logical permits");
        }
        if (token_.text == "critical") {
            Lexer lookahead = lexer_;
            const auto next = lookahead.next().text;
            if (next == "suspends" || next == "susp" || next == "suspend")
                fail("E_CRITICAL_SUSPENDS_DECL: native critical body cannot suspend");
            fail("E_CRITICAL_UNLOWERED: native critical declaration requires compiler lowering and scheduler-owned logical critical tickets");
        }
        if (token_.text == "actor" || token_.text == "async" ||
            token_.text == "generator" || token_.text == "isoactor") {
            fail("native actor/async declaration requires actor frames, suspension-aware borrow checking and LLVM lowering");
        }
        if (source_async) {
            if (token_.text == "gen" || token_.text == "generator")
                fail("native async gen* requires scheduler-owned async iterator continuation lowering");
            if (!accept("fnc"))
                fail("native first async Future<int> producer requires async fnc");
        } else if (owner.empty()) {
            if (!accept("fnc") && !accept("routine") && !scalar_return_prefix_ahead())
                fail("expected fnc, routine or a scalar return-first callable");
        }
        // Compatibility spellings remain fail-closed in this first native
        // slice. Canonical bare sync gen* is handled by scalar_generator().
        if ((token_.text == "gen" && peek_next().text != "(" && peek_next().text != "<") || token_.text == "generator") {
            fail("native generator v1 requires iterator-frame, ownership and LLVM continuation lowering");
        }
        if (at_unsupported_critical_mode()) {
            fail("native reader/writer critical declaration requires compiler-checked RW gate and scheduler-owned logical permits");
        }
        prefix_result = scalar_return_prefix_ahead();
        if (prefix_result) {
            if (source_async || value.foreign_import)
                fail("native async/foreign return prefix requires separate ABI qualification");
            consume_scalar_return_prefix(value);
        }
        value.name = owner.empty() ? identifier() : owner + "." + identifier();
        if (types::protected_core_identity(value.name))
            fail("E_PRELUDE_SPOOF: callable cannot replace compiler-owned core identity");
        if (native_reserved_io_callable_name(value.name))
            fail("native I/O callable name is compiler-owned until typed registry, "
                 "nonblocking transport and continuation lowering are available");
        if (!owner.empty() && token_.text == "<") fail("native generic methods require typed receiver monomorphization");
        if (accept("<")) {
            if (accept(">")) fail("native generic declaration cannot be empty");
            do {
                GenericParameter slot;
                slot.name = identifier();
                if (slot.name == "boolean") boolean_nominal_seen_ = true;
                if (slot.name == "_" || slot.name.rfind("$", 0) == 0)
                    fail("invalid generic parameter name");
                for (const auto& prior : value.generic_parameters)
                    if (prior.name == slot.name)
                        fail("duplicate generic parameter '" + slot.name + "'");
                if (accept("=")) {
                    if (accept("int")) {
                        slot.default_type = "int";
                    } else if (token_.kind == Kind::Identifier &&
                               scalar_alias_targets_.count(std::string(token_.text))) {
                        const std::string alias = identifier();
                        if (resolve_scalar_alias(alias) != ScalarType::I64)
                            fail("native scalar generic default requires int ABI");
                        slot.default_type = "int";
                    } else {
                        const std::string dependency = identifier();
                        const bool earlier = std::any_of(value.generic_parameters.begin(),
                            value.generic_parameters.end(),
                            [&](const GenericParameter& p) { return p.name == dependency; });
                        if (!earlier) fail("forward or self-referential generic default");
                        slot.default_type = dependency;
                    }
                }
                value.generic_parameters.push_back(std::move(slot));
            } while (accept(","));
            require(">");
        }
        if (value.name == "main" && !value.generic_parameters.empty())
            fail("native entrypoint main cannot be generic");
        }
        require("(");
        if (alias_extension) {
            Parameter self;
            self.name = "self";
            self.pending_type_alias = extension_receiver_alias_;
            self.mode = Parameter::Mode::Value;
            value.parameters.push_back(std::move(self));
        }
        if (!owner.empty()) {
            Parameter receiver;
            receiver.name = "self"; receiver.class_name = owner;
            receiver.mode = external_class_receiver_mutable_
                ? Parameter::Mode::BorrowMut : Parameter::Mode::Borrow;
            if (external_class_receiver_active_ &&
                    (token_.text == "self" ||
                    (token_.text == "mut" && peek_next().text == "self")))
                fail("NATIVE_MTD_DUPLICATE_SELF: receiver is already declared in mtd header");
            if (accept("mut")) {
                require("self");
                receiver.mode = Parameter::Mode::BorrowMut;
                if (accept(",")) {
                    if (token_.text == ")")
                        fail("native explicit self receiver must be followed by a parameter after ','");
                } else if (token_.text == ")" && peek_next().text == "(") {
                    // Keep legacy method(mut self)(params) syntax.
                    require(")"); require("(");
                } else if (token_.text != ")") {
                    fail("native explicitly typed mutable self receiver unsupported");
                }
            } else if (accept("self")) {
                // The receiver already occupies the first hidden ABI parameter.
                // A declaration-level self marker consumes no source argument.
                if (accept(",")) {
                    if (token_.text == ")")
                        fail("native explicit self receiver must be followed by a parameter after ','");
                } else if (token_.text != ")") {
                    fail("native explicitly typed read self receiver unsupported");
                }
            }
            value.parameters.push_back(std::move(receiver));
        }
        if (!accept(")")) {
            do {
                if (token_.text == "@")
                    fail("native @Default parameter annotation requires checked literal, Option and ownership ABI lowering");
                // 'structural' and 'tuple' stay ordinary names in a name slot.
                if (token_.text == "structural" &&
                        (peek_next().text == "(" || peek_next().text == "tuple"))
                    fail("native structural positional tuple requires verified readonly-width and nonescape lowering");
                if (token_.text == "(" || (token_.text == "tuple" && peek_next().text == "("))
                    fail("native positional tuple parameter requires verified readonly-slot and optional-tail lowering");
                Parameter parameter;
                bool name_first = false;
                if (token_.kind == Kind::Identifier) {
                    const Token next = peek_next();
                    // Name-level omission lives BEFORE ':' in the name-first
                    // spelling. This is not a type-position Option<T> suffix.
                    if (next.text == "?") {
                        Lexer lookahead = lexer_;
                        (void)lookahead.next();
                        if (lookahead.next().text == ":")
                            fail("E_OPTIONAL_FORMAL_ABI_UNSUPPORTED: 'name?: T' "
                                 "is an omittable formal, not Option<T>; checked "
                                 "default/presence ABI lowering is missing");
                    }
                    if (next.text == ":") {
                        parameter.name = identifier();
                        require(":");
                        name_first = true;
                    }
                }
                if (!name_first && (token_.text=="byval" ||
                        (token_.text=="rebind" && peek_next().text=="byval"))) {
                    read_passing_prefix(parameter,true);
                    if (parameter.rebindable && parameter.passing!=Parameter::Passing::Direct)
                        fail("E_BYVAL_MODE: unsupported rebind prefix");
                }
                if (token_.text == "borrow") {
                    const auto marker_offset = token_.offset + token_.text.size();
                    advance();
                    // Canonical attached bang is an alias for the existing
                    // parameter ownership mode; a spaced bang is not a modifier.
                    if (token_.text == "!" && token_.offset == marker_offset) advance();
                    parameter.mode = accept("mut") ? Parameter::Mode::BorrowMut
                                                    : Parameter::Mode::Borrow;
                }
                // Nominal Result is a recognized source type boundary, never
                // an i64 overload or structurally inferred class parameter.
                reject_unlowered_result_type();
                // One type/name pass after the optional ownership marker.
                // The name-first spelling already consumed the name above.
                // Structural is contextual: permit a name slot, reject an
                // unsupported structural type after name and ownership parsing.
                if (token_.kind == Kind::Identifier && token_.text == "structural")
                    fail("native structural parameter requires verified structural shape and ABI lowering");
                if (accept("int")) {
                    parameter.scalar_type = ScalarType::I64;
                } else if (accept_boolean_type()) {
                    parameter.scalar_type = ScalarType::Bool;
                } else if (accept("string") || accept("String")) {
                    parameter.scalar_type = ScalarType::String;
                } else if (accept_pending_scalar_alias(parameter.pending_type_alias)) {
                    // Deferred scalar aliases are admitted only after full resolution.
                } else if (token_.kind == Kind::Identifier &&
                           type_only_nominals_.count(std::string(token_.text))) {
                    fail("TYPE_ALIAS_KIND_MISMATCH: trait/interface cannot be a scalar parameter");
                } else {
                    const std::size_t type_offset = token_.offset;
                    const std::string type = type_identifier();
                    if (entry_builtin_name(type)) reject_native_entry_boundary(type_offset);
                    const bool generic = std::any_of(value.generic_parameters.begin(),
                        value.generic_parameters.end(),
                        [&](const GenericParameter& p) { return p.name == type; });
                    if (generic) parameter.generic_type = type;
                    else if (is_sum_name(type)) parameter.sum_type = type;
                    else parameter.class_name = type;
                }
                if (token_.text == "?")
                    fail("E_OPTION_TYPE_ABI_UNSUPPORTED: 'T? name' is a required Option<T> "
                         "slot, not omittable; versioned Option payload ABI is not implemented");
                if (!name_first && alias_extension && token_.text == "self")
                    fail("EXTENSION_SELF_SHADOW: explicit extension parameter cannot be named self");
                if (!name_first) parameter.name = identifier();
                // The ordinary scalar/class ABI has no independently verified
                // aggregate layout. Never erase a direct boundary into it.
                if (parameter.passing==Parameter::Passing::Direct)
                    fail("E_BYVAL_LAYOUT: direct formal requires a verified struct layout");
                if (alias_extension && parameter.name == "self")
                    fail("EXTENSION_SELF_SHADOW: explicit extension parameter cannot be named self");
                if (token_.text == "?")
                    fail("E_OPTIONAL_FORMAL_ABI_UNSUPPORTED: 'T name?' is an omittable "
                         "slot, not Option<T>; verified defaults and full-arity ABI are missing");
                if (token_.text == "=")
                    fail("E_PARAMETER_DEFAULT_REQUIRES_NAME_QUESTION: a parameter default "
                         "requires an omittable 'name?' declaration and checked lowering");
                value.parameters.push_back(std::move(parameter));
            } while (accept(","));
            require(")");
        }
        reject_unlowered_result_type();
        for (const auto& parameter : value.parameters)
            if (!parameter.class_name.empty()) class_receivers_.insert(parameter.name);
        const bool arrow_return_type = !prefix_result && !accept(":");
        if (prefix_result && (token_.text == ":" || token_.text == "->"))
            fail("E_RETURN_ANNOTATION: native duplicate callable return annotation");
        if (arrow_return_type) require("->");
        if (!prefix_result && (token_.text == "tuple" || token_.text == "structural") &&
                (peek_next().text == "(" || peek_next().text == "tuple"))
            fail("native positional tuple return requires verified tuple ABI lowering");
        if (!prefix_result) {
        value.returns_void = accept("void");
        if (!value.returns_void) {
            if (accept("int")) {
                value.return_type = ScalarType::I64;
            } else if (accept_boolean_type()) {
                value.return_type = ScalarType::Bool;
            } else if (accept("string") || accept("String")) {
                value.return_type = ScalarType::String;
            } else if (accept_pending_scalar_alias(value.pending_return_type_alias)) {
                // Deferred scalar aliases are admitted only after full resolution.
            } else if (token_.kind == Kind::Identifier &&
                       type_only_nominals_.count(std::string(token_.text))) {
                fail("TYPE_ALIAS_KIND_MISMATCH: trait/interface cannot be a scalar return type");
            } else {
                const std::size_t type_offset = token_.offset;
                const std::string type = type_identifier();
                if (entry_builtin_name(type)) reject_native_entry_boundary(type_offset);
                const bool generic = std::any_of(value.generic_parameters.begin(),
                    value.generic_parameters.end(),
                    [&](const GenericParameter& p) { return p.name == type; });
                if (is_sum_name(type)) value.return_sum = type;
                else if (!generic) value.return_class = type;
                value.return_type = ScalarType::I64;
            }
        }
        }
        if (token_.text == "?")
            fail("E_OPTION_RETURN_ABI_UNSUPPORTED: type-level '?' returns Option<T>, "
                 "not an omitted argument; native tagged return ABI is missing");
        if (accept("using")) {
            value.has_declared_effects = true;
            do {
                std::string name = identifier();
                if (accept(".")) name += "." + identifier();
                FunctionEffect effect;
                try { effect = FunctionEffects::parse(name); }
                catch (const std::invalid_argument&) {
                    fail("unknown function effect '" + name + "'");
                }
                const auto bit = static_cast<std::uint32_t>(effect);
                if (value.declared_effects.bits & bit)
                    fail("duplicate function effect '" + name + "'");
                value.declared_effects.bits |= bit;
            } while (accept(","));
        }
        if (!owner.empty() && value.has_declared_effects)
            fail("native method using effects require receiver effect summaries");
        if (value.foreign_import) {
            // Production AST shape, but the M1 symbol/target/capability scope
            // is deliberately fixed while actor runtime admission is pending.
            const bool params_ok = value.parameters.size() == 2 &&
                std::all_of(value.parameters.begin(), value.parameters.end(),
                    [](const Parameter& param) {
                        return param.scalar_type == ScalarType::I64 &&
                            param.mode == Parameter::Mode::Value &&
                            param.class_name.empty() && param.generic_type.empty() &&
                            param.pending_type_alias.empty() && param.sum_type.empty();
                    });
            if (value.name != "atto_add_i64" || !params_ok ||
                    value.returns_void || value.return_type != ScalarType::I64 ||
                    !value.pending_return_type_alias.empty() ||
                    !value.return_class.empty() || !value.return_sum.empty() ||
                    !value.generic_parameters.empty() ||
                    !value.has_declared_effects ||
                    value.declared_effects.bits !=
                        static_cast<std::uint32_t>(FunctionEffect::Ffi))
                fail("ffi declaration requires exact approved i64(i64,i64) and using ffi");
            require(";");
            return value;
        }
        if (accept("requires")) {
            // Never accept an uncertified realtime property as a mere annotation.
            fail("native requires clause awaits verified WCET/allocation/blocking analysis");
        }
        // Arrow/:: is an expression-sequence body, not an alternate ABI.
        // Represent intermediate expressions in compiler-owned ANF locals and
        // the terminal expression in the existing checked Function.result.
        // This subset supports fnc, routine, class methods and extensions;
        // unsupported complex local types still fail closed.
        // Java parity: a free/module callable may omit '::' only if the first
        // body token begins on a later physical source line than its complete
        // return type; the body is then the same expression sequence.
        // Return-first callables accept exactly the same three explicit-body
        // spellings as the Java parser: braces, begin/end, or bare return/end.
        // Do not interpret a brace as a compact expression sequence.
        const bool explicit_end_body = token_.text == "::";
        const bool unmarked_end_candidate = owner.empty() && arrow_return_type &&
            token_.text != "{" && token_.text != "::";
        const bool newline_end_body = unmarked_end_candidate && last_token_end_ <= token_.offset &&
            source_.substr(last_token_end_, token_.offset - last_token_end_)
                .find_first_of("\r\n") != std::string_view::npos;
        // Version 2's unmarked end is a statement body, never a comma tail.
        // The verified LLVM scalar slice handles one explicit scalar return.
        if (language_version_ == 2 && unmarked_end_candidate) {
            if (!accept_return_marker())
                fail("E_LANGUAGE_VERSION: v2 unmarked body requires explicit return; comma tails require '::'");
            if (value.returns_void)
                fail("E_UNSUPPORTED: native v2 void body needs typed lowering");
            value.result = expression();
            if (token_.text == ",")
                fail("E_LANGUAGE_VERSION: v2 comma tail requires '::'");
            require(";");
            require("end");
            return value;
        }
        if (explicit_end_body || newline_end_body || (prefix_result && token_.text != "{") ||
                (language_version_ == 1 && unmarked_end_candidate)) {
            if (!arrow_return_type && !prefix_result)
                fail("native '::' body requires '->' return syntax");
            if (prefix_result) {
                if (token_.text == "::")
                    fail("return-first callable does not take a second '::' body marker");
                // Effects need an unambiguous boundary. A pure body can use
                // 'begin' on the same line, a later line, or bare return/end.
                if (value.has_declared_effects && token_.text != "begin")
                    fail("return-first using-effects callable requires begin");
                accept("begin");
                // No implicit final-expression returns for named Atto functions.
                if (token_.text != "return" && token_.text != "end" &&
                        token_.text != "int" && token_.text != "bool" &&
                        token_.text != "string" && token_.text != "String" &&
                        token_.text != "const" && token_.text != "val" &&
                        token_.text != "let")
                    fail("return-first body requires an explicit return or checked local");
            } else if (explicit_end_body) require("::");
            bool terminal = false;
            bool explicit_return = false;
            while (token_.text != "end") {
                if (token_.kind == Kind::End)
                    fail("unterminated native comma expression body");
                if (token_.text == ",")
                    fail("native comma expression body contains an empty item");
                if (accept_return_marker()) {
                    explicit_return = true;
                    if (value.returns_void) {
                        if (token_.text != "end") require(";");
                    } else {
                        value.result = expression();
                        accept(";");
                    }
                    terminal = true;
                } else {
                    bool local = token_.text == "int" || token_.text == "bool"
                        || token_.text == "string" || token_.text == "String"
                        || token_.text == "const" || token_.text == "val"
                        || token_.text == "let";
                    if (local) {
                        LocalBinding binding;
                        binding.offset = token_.offset;
                        if (token_.text == "const" || token_.text == "val" || token_.text == "let") {
                            const std::string mode(token_.text);
                            advance();
                            binding.owner_mutable = mode != "const";
                            binding.assignable = mode == "let";
                        }
                        if (accept("int")) binding.scalar_type = ScalarType::I64;
                        else if (accept("bool")) binding.scalar_type = ScalarType::Bool;
                        else if (accept("string") || accept("String"))
                            binding.scalar_type = ScalarType::String;
                        else fail("native comma body local requires checked scalar type");
                        binding.name = identifier();
                        require("=");
                        binding.initializer = expression();
                        value.locals.push_back(std::move(binding));
                        if (!accept(","))
                            fail("native comma body local must be followed by ',' and an expression");
                        reject_missing_comma_item();
                        continue;
                    }
                    auto evaluated = expression();
                    if (accept(",")) {
                        reject_missing_comma_item();
                        LocalBinding discarded;
                        discarded.name = "$effect" + std::to_string(value.locals.size());
                        discarded.initializer = std::move(evaluated);
                        value.locals.push_back(std::move(discarded));
                        continue;
                    }
                    if (value.returns_void) {
                        LocalBinding discarded;
                        discarded.name = "$effect" + std::to_string(value.locals.size());
                        discarded.initializer = std::move(evaluated);
                        value.locals.push_back(std::move(discarded));
                    } else {
                        value.result = std::move(evaluated);
                    }
                    terminal = true;
                }
                if (token_.text != "end")
                    fail("native comma expression body requires a single terminal result");
            }
            if (!value.returns_void && (!terminal || (prefix_result && !explicit_return)))
                fail("RETURN_EXPLICIT_REQUIRED: non-void return-first callable needs explicit return");
            require("end");
            if (prefix_result && !accept(".")) accept(";");
            return value;
        }
        if (owner.empty() && arrow_return_type && token_.text == "return")
            fail("native compact end-delimited callable requires '::' before same-line body");
        require("{");
        if (leading_scalar_binding_ahead()) {
            if (!owner.empty() || value.name != "main" || value.async_source_i64 ||
                value.returns_void || value.return_type != ScalarType::I64 ||
                !value.parameters.empty() || !value.generic_parameters.empty() ||
                !value.return_class.empty() || !value.return_sum.empty() ||
                !value.pending_return_type_alias.empty() || value.has_declared_effects ||
                alias_extension)
                fail("NATIVE_LEADING_LAMBDA_SCOPE: restricted synchronous scalar main");
            parse_leading_scalar_binding(value);
            require("}");
            return value;
        }
        if (aggregate_profile_ahead()) {
            if (!owner.empty() || value.name != "main" || value.async_source_i64 ||
                    value.returns_void || value.return_type != ScalarType::I64 ||
                    !value.parameters.empty() || !value.generic_parameters.empty() ||
                    !value.return_class.empty() || !value.return_sum.empty() ||
                    !value.pending_return_type_alias.empty() || value.has_declared_effects ||
                    alias_extension)
                fail("E_NAMED_AGGREGATE_PROFILE: restricted synchronous zero-argument int main");
            // Scope rollback is unconditional, including failed parses.
            struct RestoreNamedAggregates {
                NamedAggregateMap& target;
                std::unordered_map<std::string, NamedAggregateField>& scalars;
                ~RestoreNamedAggregates() { target.clear(); scalars.clear(); }
            } restore_named{named_aggregate_locals_, named_aggregate_scalars_};
            NamedAggregateMap aliases;
            while (named_aggregate_ahead() || aggregate_scalar_prefix_ahead()) {
                if (named_aggregate_ahead()) parse_named_aggregate(aliases);
                else parse_aggregate_scalar_prefix(aliases);
            }
            require_return_marker();
            value.result = expression();
            require(";");
            require("}");
            return value;
        }
        auto array_effect_ahead = [&] {
            return peek_next().text == "." && std::any_of(value.locals.begin(), value.locals.end(),
                [&](const LocalBinding& local) { return local.int_array && local.name == token_.text; });
        };
        auto source_task_local = [&]() {
            if (!(token_.text == "let" && peek_next().text == "Task"))
                return false;
            if (!owner.empty() || value.name != "main" ||
                    !value.parameters.empty())
                fail("native Task<int> v1 requires zero-argument top-level main");
            if (!value.source_tasks.empty())
                fail("native Task<int> v1 supports exactly one source Task");
            if (!value.locals.empty() || !value.actor_spawns.empty() ||
                    !value.ready_future_name.empty())
                fail("native Task<int> v1 must be the first lexical binding");

            SourceTaskI64Binding task;
            task.offset = token_.offset;
            require("let");
            require("Task");
            require("<");
            require("int");
            require(">");
            task.name = identifier();
            require("=");
            require("task");
            require("{");
            require_return_marker();
            task.result = expression();
            require(";");
            require("}");
            require(";");
            if (!native_capture_free_task_tree(*task.result))
                fail("native Task<int> v1 producer must be capture-free and scalar");
            value.source_tasks.push_back(std::move(task));
            return true;
        };
        auto source_future_pipeline_local = [&]() {
            if (!((token_.text == "let" || token_.text == "val" ||
                    token_.text == "const") && peek_next().text == "Future"))
                return false;
            Lexer look = lexer_;
            const auto future = look.next();
            const auto open = look.next();
            const auto payload = look.next();
            if (future.text != "Future" || open.text != "<" ||
                    payload.text != "int")
                return false;
            if (!owner.empty() || value.name != "main" ||
                    !value.parameters.empty())
                fail("native Future<int> pipeline v1 requires zero-argument top-level main");
            if (!value.future_pipelines.empty() || !value.source_tasks.empty())
                fail("native Future<int> pipeline v1 supports exactly one live Future");
            if (!value.locals.empty() || !value.actor_spawns.empty() ||
                    !value.ready_future_name.empty())
                fail("native Future<int> pipeline v1 must be the first lexical binding");

            SourceFuturePipelineI64Binding pipeline;
            pipeline.offset = token_.offset;
            advance();
            require("Future");
            require("<");
            require("int");
            require(">");
            pipeline.name = identifier();
            require("=");

            bool parenthesized_take = false;
            bool consume_pipeline_root = false;
            if (accept("rt")) {
                require("take");
                consume_pipeline_root = true;
            } else if (token_.text == "take") {
                Lexer probe = lexer_;
                const Token bang = probe.next();
                if (bang.text == "!" &&
                        bang.offset == token_.offset + token_.text.size()) {
                    advance(); // take
                    require("!");
                    consume_pipeline_root = true;
                }
            }
            if (consume_pipeline_root) {
                pipeline.root_consumed = true;
                parenthesized_take = accept("(");
            }

            pipeline.producer_function = identifier();
            require("(");
            require(")");
            if (parenthesized_take) {
                if (token_.text == "|>")
                    fail("taking an already-lifted pipeline is not yet supported");
                require(")");
            }
            if (token_.text != "|>")
                fail("native Future<int> pipeline v1 requires at least one |> stage");
            while (accept("|>")) {
                if (pipeline.stages.size() >= 128)
                    fail("Future pipeline exceeds 128 stages");
                pipeline.stages.push_back(identifier());
                if (accept("(")) {
                    if (token_.text != ")")
                        fail("native Future<int> pipeline stage requires no extra arguments");
                    require(")");
                }
            }
            require(";");
            value.future_pipelines.push_back(std::move(pipeline));
            return true;
        };
        auto ready_future_local = [&]() {
            if (!((token_.text == "const" || token_.text == "val") &&
                    peek_next().text == "Future")) return false;
            if (!value.ready_future_name.empty())
                fail("native source supports only one Future<void> readiness token");
            advance();
            require("Future");
            require("<");
            if (!accept("void"))
                fail("Future<T> requires native continuation lowering");
            require(">");
            value.ready_future_name = identifier();
            require("=");
            value.ready_future_actor = identifier();
            require(".");
            require("get_ready");
            require("(");
            require(")");
            const bool bound = std::any_of(value.actor_spawns.begin(),
                value.actor_spawns.end(), [&](const ActorSpawnBinding& spawn) {
                    return spawn.name == value.ready_future_actor;
                });
            if (!bound)
                fail("Future<void> requires previously spawned ActorRef.get_ready");
            require(";");
            return true;
        };
        auto native_box_local = [&]() -> bool {
            if (!(token_.text == "val" && peek_next().text == "Box"))
                return false;
            // Restrict to the already-proven hosted owned-i64 region and
            // immutable single-owner, no-escape synchronous main. This does
            // not admit actor transport, Box moves, asynchronous suspension
            // or a guest-visible raw pointer.
            if (!experimental_owned_int_)
                fail("ATTO_BOX_MAIN_V1_REJECT: requires --experimental-owned-int");
            if (!owner.empty() || value.name != "main" || value.async_source_i64 ||
                    !value.parameters.empty() || !value.locals.empty() ||
                    !value.source_tasks.empty() || !value.future_pipelines.empty() ||
                    !value.actor_spawns.empty() || !box_receivers_.empty())
                fail("ATTO_BOX_MAIN_V1_REJECT: one local Box<int> only in synchronous zero-arg main");
            LocalBinding binding;
            binding.offset = token_.offset;
            binding.native_box_i64 = binding.heap_owned = true;
            require("val"); require("Box"); require("<");
            if (!accept("int"))
                fail("ATTO_BOX_MAIN_V1_REJECT: only Box<int> is supported");
            require(">");
            binding.name = identifier();
            require("=");
            require("Box"); require("<");
            if (!accept("int"))
                fail("ATTO_BOX_MAIN_V1_REJECT: only Box<int> constructor is supported");
            require(">"); require("(");
            auto initial = make_expression(Expression::Kind::Integer, token_.offset);
            initial->integer = signed_integer_literal();
            binding.initializer = std::move(initial);
            require(")"); require(";");
            box_receivers_.insert(binding.name);
            value.locals.push_back(std::move(binding));
            return true;
        };
        while (token_.text == "const" || token_.text == "val" || token_.text == "let" ||
                token_.text == "int" || token_.text == "bool" ||
                token_.text == "string" || token_.text == "String" ||
                token_.text == "@" || token_.text == "mut" || token_.text == "stdio" ||
                (token_.text == "process" && peek_next().text == ".") || array_effect_ahead()) {
            if (at_literal_transfer_binding()) {
                value.locals.push_back(literal_transfer_binding());
                continue;
            }
            if (native_box_local()) continue;
            // Typed Future<void> is admitted ONLY as a linear lexical alias
            // for one already-spawned ActorRef.get_ready() lifecycle promise.
            // No scalar/object borrow crosses this suspension, and general
            // Future<T> / async lowering must remain fail-closed.
            if (source_task_local()) continue;
            if (source_future_pipeline_local()) continue;
            if (ready_future_local()) continue;
            if (token_.text == "mut")
                fail("E_MUT_QUALIFIER: bare mut requires an explicit const, val or let binding");
            LocalBinding binding;
            // A non-mut let Class is still not a const declaration.
            // This independent lexical proof prevents mutable/rebindable
            // class sources from acquiring readonly pattern authority.
            bool literal_const_class_owner = false;
            binding.offset = token_.offset;
            const bool type_first_const = token_.text == "int" || token_.text == "bool" ||
                    token_.text == "String" || token_.text == "string";
            // The scalar alias uses the existing val owner path. Do not
            // admit aggregate/capability owners through this bounded slice.
            const bool scalar_const_mut = token_.text == "const" && peek_next().text == "mut";
            Lexer sum_look = lexer_; auto sum_first = sum_look.next();
            if (scalar_const_mut) {
                sum_first = sum_look.next();
                Lexer check = sum_look;
                const auto second = check.next();
                const auto third = check.next();
                const auto fourth = check.next();
                const bool typed_prefix = (sum_first.text == "int" || sum_first.text == "bool") &&
                    second.kind == Kind::Identifier && third.text == "=";
                const bool typed_right = sum_first.kind == Kind::Identifier &&
                    (second.text == ":" || second.text == "as") &&
                    (third.text == "int" || third.text == "bool") && fourth.text == "=";
                if (!typed_prefix && !typed_right)
                    fail("E_CONST_MUT_UNSUPPORTED: only typed int/bool local alias admitted");
            }
            // The type-right spelling is an explicit constant, not a runtime
            // val fallback: const name: int = e == const int name = e.
            // Independent lookahead: sum_look stays at the first token for
            // the let-mut and scalar-alias checks below.
            // Name-first 'as' is a type annotation, not a postfix cast.
            // Admit only the existing primitive scalar profile for val/let;
            // preserve the existing const colon route and capability paths.
            const bool type_right_const =
                    (token_.text == "const" || token_.text == "val" || token_.text == "let") &&
                    sum_first.kind == Kind::Identifier &&
                    [&] {
                        Lexer right = sum_look;
                        const auto separator = right.next();
                        if (separator.text == ":" && token_.text == "const") {
                            // Owned values, actor refs and Future wrappers have
                            // independent admission and diagnostics.
                            const auto type = right.next().text;
                            return type != "owned" && type != "ActorRef" && type != "Future";
                        }
                        if (separator.text != "as") return false;
                        const auto type = right.next();
                        return (type.text == "int" || type.text == "bool" ||
                                type.text == "string" || type.text == "String") &&
                                right.next().text == "=";
                    }();
            if (token_.text == "let" && sum_first.text == "mut") sum_first = sum_look.next();
            // Java: `val Count c = 42;` with `type Count = int;` is the same
            // scalar local as `val c: Count = 42;`. Only a declared scalar alias
            // followed by a binding name takes this path; class names do not.
            const bool alias_prefixed =
                    (token_.text == "val" || token_.text == "const" || token_.text == "let") &&
                    sum_first.kind == Kind::Identifier &&
                    scalar_alias_targets_.count(std::string(sum_first.text)) &&
                    sum_look.next().kind == Kind::Identifier;
            if (token_.text == "@" ||
                    ((token_.text == "int" || token_.text == "bool") && peek_next().text == "@") ||
                    (token_.text == "val" && peek_next().text == "mut")) {
                // Bounded root scalar alias admission. The ordinary semantic
                // pass still checks inferred types and fixed-root permissions.
                const bool redundant = token_.text == "val";
                const bool typed_prefix = token_.text == "int" || token_.text == "bool";
                bool typed = typed_prefix;
                if (typed_prefix) {
                    binding.scalar_type = token_.text == "bool" ? ScalarType::Bool : ScalarType::I64;
                    advance(); require("@");
                } else {
                    advance();
                }
                if (redundant) {
                    const auto warning_offset = token_.offset;
                    require("mut");
                    std::fprintf(stderr, "warning[redundant_mut] byte=%zu: 'val' already implies mutable contents\n", warning_offset);
                    binding.owner_mutable = true;
                } else {
                    binding.owner_mutable = accept("mut");
                }
                binding.assignable = false;
                auto scalar_type = [&]() {
                    if (accept("int")) return ScalarType::I64;
                    if (accept("bool")) return ScalarType::Bool;
                    fail("E_SIGIL_SCALAR_ONLY: expected int or bool");
                    return ScalarType::I64;
                };
                if (!typed && (token_.text == "int" || token_.text == "bool")) {
                    binding.scalar_type = scalar_type(); typed = true;
                }
                binding.name = identifier();
                if (!typed && (accept(":") || accept("as"))) {
                    binding.scalar_type = scalar_type(); typed = true;
                }
                require("=");
                binding.inferred_scalar = !typed;
                binding.initializer = expression();
            } else if (alias_prefixed || type_first_const || type_right_const ||
                    ((token_.text == "val" || token_.text == "const" || token_.text == "let") &&
                    (sum_first.text == "int" || sum_first.text == "bool" || sum_first.text == "String" || sum_first.text == "string" ||
                     (sum_first.text == "boolean" && sum_look.next().kind == Kind::Identifier)))) {
                const std::string mode = scalar_const_mut ? "val" :
                    type_first_const ? "const" : std::string(token_.text);
                if (!type_first_const) {
                    advance();
                    if (scalar_const_mut) require("mut");
                    else if (mode == "let") accept("mut");
                }
                binding.owner_mutable = mode != "const"; binding.assignable = mode == "let";
                if (type_right_const) {
                    binding.name = identifier();
                    if (!accept("as")) require(":");
                }
                if (alias_prefixed || (type_right_const &&
                        token_.kind == Kind::Identifier &&
                        scalar_alias_targets_.count(std::string(token_.text)))) {
                    binding.pending_type_alias = std::string(token_.text);
                    advance();
                    binding.scalar_type = resolve_scalar_alias(binding.pending_type_alias);
                } else {
                    binding.scalar_type = accept_boolean_type() ? ScalarType::Bool : (accept("String") || accept("string")) ? ScalarType::String : ScalarType::I64;
                    if (binding.scalar_type == ScalarType::I64) require("int");
                }
                if (!type_right_const) binding.name = identifier();
                if (token_.text == ";") fail("E_MISSING_INITIALIZER: explicit initializer required");
                require("=");
                // Lower a terminal unary `pending |> std.await` through
                // the *same* checked Future/Task await slot and ownership
                // obligations as `await pending`. No implicit flattening,
                // general Future<T> or first-class lambda support is claimed.
                // Exact four-token lookahead avoids misidentifying ordinary
                // scalar value pipelines or user member calls as the core
                // suspension adapter.
                bool std_await_stage = false;
                if (token_.kind == Kind::Identifier && peek_next().text == "|>") {
                    Lexer look = lexer_;
                    std_await_stage =
                        look.next().text == "|>" &&
                        look.next().text == "std" &&
                        look.next().text == "." &&
                        look.next().text == "await";
                }
                const bool prefix_await = accept("await");
                if (prefix_await || std_await_stage) {
                    if (mode == "const")
                        fail("E_NON_CONST_INITIALIZER: await is not compile-time constant");
                    if (binding.scalar_type != ScalarType::I64)
                        fail("native scalar await requires an int result binding");
                    // A single immutable, capture-free scalar tile may execute
                    // between task submission and await. Its initializer has
                    // no receiver, loan, I/O or task-state access, so the
                    // already-emitted task start remains independent of it.
                    // This is NOT general suspension or multi-Task admission.
                    if (!value.locals.empty()) {
                        const bool pure_immutable_i64_tile =
                            value.source_tasks.size() == 1 &&
                            value.locals.size() == 1 &&
                            value.locals.front().scalar_type == ScalarType::I64 &&
                            !value.locals.front().assignable &&
                            !value.locals.front().heap_owned &&
                            !value.locals.front().int_array &&
                            value.locals.front().initializer &&
                            native_capture_free_task_tree(
                                *value.locals.front().initializer);
                        if (!pure_immutable_i64_tile)
                            fail("native first async slice requires await to immediately consume its Future/Task; only one pure immutable int tile may precede await");
                    }
                    const std::string awaited_name = identifier();
                    if (std_await_stage) {
                        require("|>");
                        require("std");
                        require(".");
                        require("await");
                    }
                    auto task = std::find_if(
                        value.source_tasks.begin(), value.source_tasks.end(),
                        [&](const SourceTaskI64Binding& item) {
                            return item.name == awaited_name;
                        });
                    if (task != value.source_tasks.end()) {
                        if (binding.name == awaited_name)
                            fail("Task<int> await result cannot shadow its Task binding");
                        if (task->awaited)
                            fail("source Task<int> must be awaited exactly once");
                        task->awaited = true;
                        binding.task_await_name = awaited_name;
                    } else {
                        auto pipeline = std::find_if(
                            value.future_pipelines.begin(),
                            value.future_pipelines.end(),
                            [&](const SourceFuturePipelineI64Binding& item) {
                                return item.name == awaited_name;
                            });
                        if (pipeline == value.future_pipelines.end())
                            fail("await requires the live source Future<int> pipeline binding");
                        if (binding.name == awaited_name)
                            fail("Future<int> await result cannot shadow its Future binding");
                        if (pipeline->awaited)
                            fail("source Future<int> pipeline must be awaited exactly once");
                        pipeline->awaited = true;
                        binding.future_await_name = awaited_name;
                    }
                } else {
                    binding.initializer = expression();
                    if (mode == "const") {
                        // Keep proven overflow rejection, but an unproven
                        // initializer is an eager runtime value, not an error.
                        const bool proven = native_const_scalar_tree(*binding.initializer, value.locals);
                        if (!proven && binding.scalar_type != ScalarType::I64 &&
                                binding.scalar_type != ScalarType::Bool)
                            fail("E_NON_CONST_INITIALIZER: runtime non-scalar constant requires verified lowering");
                    }
                }
            } else if ((token_.text == "val" || token_.text == "const" || token_.text == "let") &&
                    (sum_first.text == "Option" || sum_first.text == "Result")) {
                const auto mode = token_.text; advance(); binding.assignable = mode == "let"; binding.owner_mutable = mode == "val" || mode == "let"; if (mode == "let") accept("mut");
                binding.sum_type = type_identifier(); binding.name = identifier(); require("="); binding.initializer = expression();
            } else if (array_effect_ahead()) {
                binding.name = "$effect" + std::to_string(value.locals.size());
                binding.initializer = primary();
                if (binding.initializer->kind != Expression::Kind::ArrayCall ||
                        (binding.initializer->name != "add" && binding.initializer->name != "set"))
                    fail("native array effect supports only add(value) or set(index,value)");
            } else if (token_.text == "stdio" ||
                       (token_.text == "process" && peek_next().text == ".")) {
                // ANF: discard an effect's integer status in an unspellable
                // compiler-owned slot, preserving declaration/effect order.
                binding.name = "$effect" + std::to_string(value.locals.size());
                binding.initializer = primary();
            } else if (token_.text == "val" && peek_next().text == "Array") {
                advance(); require("Array"); require("<");
                array_element(binding);
                require(">"); binding.name = identifier(); require("=");
                require("new"); require("Array"); require("<");
                if (!binding.array_record_class.empty()) {
                    if (type_identifier() != binding.array_record_class) fail("array constructor element type mismatch");
                } else if (binding.array_element_type == ScalarType::String) {
                    if (!accept("String")) require("string");
                } else require("int");
                require(">"); require("("); require(")");
                binding.int_array = binding.owner_mutable = true;
            } else if ((token_.text == "let" && [&] {
                    Lexer look = lexer_;
                    const auto name = look.next();
                    return name.kind == Kind::Identifier && name.text != "mut" &&
                        look.next().text == "=" && look.next().text == "new" &&
                        public_class_fields_.count(std::string(look.next().text));
                }()) || (token_.text == "val" && [&] {
                    // An inferred owned Array<String> is admitted only
                    // for String.split_literal(String); the result has a
                    // compiler-owned cleanup shadow, never a raw pointer.
                    Lexer look = lexer_;
                    const Token name = look.next();
                    return name.kind == Kind::Identifier &&
                           look.next().text == "=" &&
                           look.next().text != "spawn"; // authenticated ActorRef path below
                }())) {
                const bool mutable_value = token_.text == "val";
                advance();
                binding.name = identifier();
                require("=");
                // Preserve the nominal owner for a direct constructor. This
                // uses the same class slot, validation and cleanup as a typed owner.
                if (accept("new")) {
                    binding.owner_mutable = mutable_value;
                    binding.class_name = type_identifier();
                    require("(");
                    if (!accept(")")) {
                        do binding.constructor_arguments.push_back(expression()); while (accept(","));
                        require(")");
                    }
                    binding.new_class = true;
                } else {
                    binding.initializer = expression();
                    // Keep the owned split-literal path distinct from statically
                    // inferred scalar values; the checked type environment admits
                    // only supported scalar initializers on the latter path.
                    binding.owner_mutable = true;
                    if (binding.initializer &&
                            binding.initializer->kind == Expression::Kind::ArrayCall &&
                            binding.initializer->name == "split_literal" &&
                            binding.initializer->left &&
                            binding.initializer->arguments.size() == 1) {
                        binding.int_array = true;
                        binding.array_element_type = ScalarType::String;
                    } else {
                        binding.inferred_scalar = true;
                    }
                }
            } else if ((token_.text == "val" || token_.text == "const") &&
                    [&] { Lexer look = lexer_; const auto type = look.next();
                        return type.text == "string" || type.text == "String" ||
                            (type.kind == Kind::Identifier && look.next().kind == Kind::Identifier); }()) {
                const bool mutable_value = accept("val");
                if (!mutable_value) require("const");
                binding.owner_mutable = mutable_value;
                const std::string type = type_identifier();
                binding.name = identifier();
                require("=");
                if (type == "string" || type == "String") {
                    binding.scalar_type = ScalarType::String;
                    binding.initializer = expression();
                } else {
                    binding.class_name = type;
                    if (!accept("new")) {
                        binding.initializer = expression();
                        if (binding.initializer->kind != Expression::Kind::Call &&
                                binding.initializer->kind != Expression::Kind::Conditional &&
                                binding.initializer->kind != Expression::Kind::ArrayCall)
                            fail("native class initializer requires new or immutable record value");
                        binding.record_view = true;
                    } else {
                    if (type_identifier() != type) fail("class constructor type mismatch");
                    require("(");
                    if (!accept(")")) {
                        do binding.constructor_arguments.push_back(expression()); while (accept(","));
                        require(")");
                    }
                    binding.new_class = true;
                    literal_const_class_owner = !mutable_value;
                    }
                }
            } else if (token_.text == "let" &&
                    // `let name = expr` / `let name: T = expr` is a mutable scalar
                    // binding (Java accepts inferred let); the scalar path below
                    // infers it from the initializer. Typed forms stay here.
                    ![&] { Lexer look = lexer_; const auto name = look.next();
                        const auto after = look.next();
                        return name.kind == Kind::Identifier && name.text != "mut" &&
                            (after.text == "=" || after.text == ":"); }() &&
                    accept("let")) {
                // Preserve the Java/Graal distinction between immutable
                // let Class and exclusively borrowable let mut Class.
                binding.owner_mutable = accept("mut");
                reject_unlowered_result_type();
                // Class construction is stack-only. No reference to an
                // uninitialized, moved, or temporary class can escape.
                if (token_.text == "bool") {
                    advance(); binding.scalar_type = ScalarType::Bool;
                    binding.name = identifier(); require("=");
                    binding.initializer = expression();
                } else if (token_.text == "Array") {
                    // Native slice #265: only a lexical, exclusively owned Array<int>.
                    // No implicit copies, fields, captures, cross-call transfers, or
                    // suspension can enter the current synchronous array ABI.
                    if (!binding.owner_mutable)
                        fail("native Array<int> requires let mut owner");
                    require("Array");
                    require("<");
                    array_element(binding);
                    require(">");
                    binding.name = identifier();
                    require("=");
                    require("new");
                    require("Array");
                    require("<");
                    if (!binding.array_record_class.empty()) {
                        if (type_identifier() != binding.array_record_class) fail("array constructor element type mismatch");
                    } else if (binding.array_element_type == ScalarType::String) {
                        if (!accept("String")) require("string");
                    } else require("int");
                    require(">");
                    require("(");
                    require(")");
                    binding.int_array = true;
                } else {
                binding.class_name = type_identifier();
                binding.name = identifier();
                require("=");
                if (accept("new")) {
                    const std::string ctor = type_identifier();
                    if (ctor != binding.class_name) fail("class constructor type mismatch");
                    require("(");
                    if (!accept(")")) {
                        do binding.constructor_arguments.push_back(expression());
                        while (accept(","));
                        require(")");
                    }
                    binding.new_class = true;
                } else if (!binding.owner_mutable && token_.text != "rt" &&
                        ![&] {
                            if (token_.text != "take" && token_.text != "move") return false;
                            Lexer probe = lexer_;
                            return probe.next().text == "!";
                        }()) {
                    // Like const Class, immutable let may bind the existing
                    // checked record-result path. The ownership pass still
                    // rejects an owning array-containing result without a
                    // mutable owner, and raw local aliases remain forbidden.
                    binding.initializer = expression();
                    if (binding.initializer->kind != Expression::Kind::Call &&
                            binding.initializer->kind != Expression::Kind::Conditional &&
                            binding.initializer->kind != Expression::Kind::ArrayCall)
                        fail("native class initializer requires new or immutable record value");
                    binding.record_view = true;
                } else {
                    if (accept("rt")) {
                        require("take");
                    } else {
                        if (token_.text != "take" && token_.text != "move")
                            fail("native class move requires explicit take! or rt take (move! is an alias)");
                        Lexer probe = lexer_;
                        const Token bang = probe.next();
                        if (bang.text != "!" ||
                                bang.offset != token_.offset + token_.text.size())
                            fail("E_BANG_KEYWORD_WHITESPACE: take! and move! require an adjacent bang");
                        advance();
                        require("!");
                    }
                    const bool parenthesized = accept("(");
                    // Preserve the local-place move path. A fresh direct factory
                    // call instead uses the existing owning result-region ABI.
                    auto source = expression();
                    if (parenthesized) require(")");
                    if (source->kind == Expression::Kind::Variable) {
                        binding.move_source = source->name;
                        binding.move_class = true;
                    } else if (source->kind == Expression::Kind::Call) {
                        if (!binding.owner_mutable)
                            fail("native owned factory result requires let mut owner");
                        binding.initializer = std::move(source);
                        binding.record_view = true;
                        binding.explicit_factory_take = true;
                    } else {
                        fail("native class take requires a local owner or direct owned factory result");
                    }
                }
                }
            } else {
                // A val owns mutable scalar storage; const permits only shared
                // loans. Preserve the distinction for native ownership checks.
                binding.owner_mutable = token_.text == "val";
                binding.assignable = token_.text == "let";
                binding.owner_mutable = binding.owner_mutable || binding.assignable;
                advance();
                reject_unlowered_result_type();
                binding.name = identifier();
                // Distinguish actor capabilities from scalar data before IR.
                // Unsupported generic futures never become fake blocking calls.
                if (token_.text != ":" && token_.text != "=") require(":");
                const bool explicit_type = accept(":");
                SourceType declared_type;
                bool typed_actor_ref = false;
                if (explicit_type) {
                    reject_unlowered_result_type();
                    if (accept("ActorRef")) {
                        require("<");
                        declared_type.kind = SourceType::Kind::ActorRef;
                        declared_type.argument = identifier();
                        require(">");
                        typed_actor_ref = true;
                    } else if (accept("Future")) {
                        require("<");
                        declared_type.kind = SourceType::Kind::Future;
                        // Reject on the wrapper identity itself, before parsing
                        // the inner payload. This keeps Future<Future<T>>,
                        // Future<Future<Option<T>>> and deeper shapes on the
                        // same semantic diagnostic instead of falling back to
                        // incidental generic punctuation errors.
                        if (token_.text == "Future")
                            fail("nested Future remains nested; implicit Future flatten is forbidden; native nested Future continuation lowering is unavailable");
                        if (accept("int")) declared_type.argument = "int";
                        else declared_type.argument = identifier();
                        require(">");
                        fail("Future<T> requires native continuation lowering");
                    } else {
                        // Same rule for Option, but distinguish a single
                        // Option<T> from Option<Option<T>> without consuming
                        // either wrapper. The wrapper pair alone is sufficient
                        // to establish the no-auto-flatten diagnostic.
                        if (token_.text == "Option") {
                            Lexer look = lexer_;
                            const Token open = look.next();
                            const Token nested = look.next();
                            const Token nested_open = look.next();
                            if (open.text == "<" && nested.text == "Option"
                                    && nested_open.text == "<")
                                fail("nested Option remains nested; implicit Option flatten is forbidden; native nested Option lowering is unavailable");
                        }
                        if (token_.text == "Entry")
                            reject_native_entry_boundary(token_.offset);
                        if (token_.text == "owned" && !experimental_owned_int_)
                            fail("experimental owned int requires --experimental-owned-int");
                        binding.heap_owned = experimental_owned_int_ && accept("owned");
                        if (accept("int")) {
                            binding.scalar_type = ScalarType::I64;
                        } else if (accept_boolean_type()) {
                            if (binding.heap_owned)
                                fail("native owned bool region lowering is not admitted");
                            binding.scalar_type = ScalarType::Bool;
                        } else if (accept("string") || accept("String")) {
                            if (binding.heap_owned) fail("owned string qualifier is unsupported");
                            binding.scalar_type = ScalarType::String;
                        } else if (token_.kind == Kind::Identifier &&
                                   scalar_alias_targets_.count(std::string(token_.text))) {
                            binding.pending_type_alias = identifier();
                        } else if (token_.kind == Kind::Identifier &&
                                   type_only_nominals_.count(std::string(token_.text))) {
                            fail("TYPE_ALIAS_KIND_MISMATCH: trait/interface cannot be a scalar local");
                        } else {
                            fail("native scalar local requires int, bool or checked scalar alias");
                        }
                    }
                }
                require("=");
                if (accept("spawn")) {
                    if (explicit_type && !typed_actor_ref)
                        fail("spawn initializer requires ActorRef<T> type or inference");
                    ActorSpawnBinding spawned;
                    spawned.name = binding.name;
                    spawned.offset = binding.offset;
                    spawned.actor_type = identifier();
                    spawned.declared_type.kind = SourceType::Kind::ActorRef;
                    spawned.declared_type.argument =
                        typed_actor_ref ? declared_type.argument : spawned.actor_type;
                    if (spawned.declared_type.argument != spawned.actor_type)
                        fail("ActorRef<T> type mismatch with spawned actor");
                    require("(");
                    if (token_.text != ")") fail("expected ')'");
                    // Only this authenticated spawn boundary classifies the
                    // next contextual 'with' as actor policy, not record update.
                    advance(true);
                    // Empty grouped options request no overrides. Preserve the
                    // normal typed spawn binding and deny any nonempty section.
                    if (accept("with")) {
                        if (!accept("{"))
                            fail("E_SPAWN_OPTIONS_UNSUPPORTED: grouped actor spawn requires typed initialization, resource admission and runtime lowering");
                        std::unordered_set<std::string> sections;
                        while (!accept("}")) {
                            const auto section = token_.text;
                            if (section != "schedule" && section != "resources" && section != "init")
                                fail("E_SPAWN_OPTION_SECTION: unknown grouped spawn section");
                            if (!sections.emplace(section).second)
                                fail("E_SPAWN_OPTION_DUPLICATE: duplicate grouped spawn section");
                            advance();
                            require("{");
                            if (!accept("}"))
                                fail("E_SPAWN_OPTIONS_UNSUPPORTED: grouped actor spawn requires typed initialization, resource admission and runtime lowering");
                        }
                    }
                    // A source 'pipe' is a typed graph construction with
                    // atomic connections, bounded DATA, distinct supervisor
                    // CONTROL, and physical shutdown barriers. Never lower
                    // a partial chain as an ordinary actor spawn.
                    if (token_.text == "pipe" || token_.text == "rpipe")
                        fail("NATIVE_ACTOR_PIPE_UNSUPPORTED: typed continuous pipe/rpipe requires "
                             "guest port, mailbox, checked error completion and supervisor lowering");
                    if (token_.text == "pipe")
                        fail("NATIVE_ACTOR_PIPE_UNSUPPORTED: typed actor pipe requires guest port, mailbox and supervisor lowering");
                    if (token_.text == "rpipe")
                        fail("E_ACTOR_PIPE_BACKEND_UNSUPPORTED: 'rpipe' requires reversed typed roles, authenticated guest ports and native mailbox lowering");
                    require(";");
                    value.actor_spawns.push_back(std::move(spawned));
                    continue;
                }
                if (typed_actor_ref) fail("ActorRef<T> requires spawn initializer");
                // Unannotated scalar locals use the *actual* initializer type;
                // no default-to-i64 or conversion on a failed inference.
                binding.inferred_scalar = !explicit_type;
                binding.initializer = expression();
            }
            require(";");
            if (!binding.class_name.empty()) class_receivers_.insert(binding.name);
            // Only a function-local, stack-constructed const record is
            // currently eligible for pattern field projection. Parameters,
            // borrowed aliases, mutable owners and nested scopes are not.
            // Do not let an ordinary later binding with the same spelling
            // inherit an earlier class pattern authority.
            class_literal_locals_.erase(binding.name);
            if (literal_const_class_owner && binding.new_class &&
                    !binding.owner_mutable && !binding.class_name.empty()) {
                class_literal_locals_.emplace(binding.name, binding.class_name);
            }
            value.locals.push_back(std::move(binding));
        }
        for (const auto& task : value.source_tasks)
            if (!task.awaited)
                fail("source Task<int> must be awaited exactly once");

        // Restrict the first general-source CFG slice to synchronous
        // if/else arms containing field writes or direct function calls.
        // They may change owned scalar state only when both predecessors
        // agree at the join; checked below by the ownership verifier.
        std::function<std::vector<Statement>(bool, bool)> branch_arm;
        std::function<Statement()> dispatch_statement;
        std::function<Statement()> using_telemetry_span;
        std::function<Statement()> telemetry_log_info;
        std::unordered_set<std::string> active_trace_aliases;
        std::function<Statement()> foreach_statement;
        std::function<Statement()> scalar_loop_statement;
        std::size_t scalar_loop_depth = 0;
        auto scoped_local = [&](bool ordered_root) {
            Statement statement; statement.kind = Statement::Kind::ScopedLocal;
            statement.offset = token_.offset;
            if (at_literal_transfer_binding()) {
                statement.branch_local = std::make_unique<LocalBinding>(literal_transfer_binding(true));
                return statement;
            }
            const bool default_readonly =
                token_.text == "int" || token_.text == "bool" ||
                token_.text == "string" || token_.text == "String";
            const bool mutable_slot = token_.text == "let";
            const bool mutable_referent = !default_readonly && token_.text != "const";
            if (!default_readonly) advance();
            const bool explicit_mutable = mutable_slot && accept("mut");
            if (token_.text == "owned") fail("branch-local owned value requires destructor/drop lowering");
            auto local = std::make_unique<LocalBinding>(); local->offset = statement.offset;
            local->assignable = mutable_slot; local->owner_mutable = mutable_referent;
            // Canonical AttoNATS validates early before creating token
            // arrays. This ordered, scoped lexical owner must share the
            // same checked String/Array region semantics as an initial val.
            // Preserve the exact split_literal owner shape; all other inferred
            // initializers must pass the existing checked scalar inference.
            if (!mutable_slot && mutable_referent &&
                    token_.kind == Kind::Identifier &&
                    [&] { Lexer look = lexer_; return look.next().text == "="; }()) {
                local->name = identifier();
                require("=");
                local->initializer = expression();
                if (local->initializer &&
                        local->initializer->kind == Expression::Kind::ArrayCall &&
                        local->initializer->name == "split_literal" &&
                        local->initializer->left &&
                        local->initializer->arguments.size() == 1) {
                    local->int_array = true;
                    local->array_element_type = ScalarType::String;
                    local->owner_mutable = true;
                } else {
                    local->inferred_scalar = true;
                    local->owner_mutable = false;
                }
                require(";");
                statement.branch_local = std::move(local);
                return statement;
            }
            if (accept("Array")) {
                local->owner_mutable = mutable_slot ? explicit_mutable : mutable_referent;
                require("<"); array_element(*local); require(">");
                local->int_array = true;
                local->name = identifier(); require("=");
                require("new"); require("Array"); require("<");
                LocalBinding constructed; array_element(constructed); require(">");
                if (constructed.array_element_type != local->array_element_type ||
                        constructed.array_record_class != local->array_record_class)
                    fail("array constructor element type mismatch");
                require("("); require(")"); require(";");
                statement.branch_local = std::move(local); return statement;
            }
            auto type_name = [&]() -> std::string {
                for (const auto* scalar : {"int", "bool", "string", "String"})
                    if (accept(scalar)) return scalar;
                return type_identifier();
            };
            if (token_.kind == Kind::Identifier && peek_next().text == "=") {
                // Branch-local inferred binding: const x = expression;
                // resolved against the predecessor's checked type environment.
                local->name = identifier();
                local->inferred_scalar = true;
                require("="); local->initializer = expression(); require(";");
                statement.branch_local = std::move(local); return statement;
            }
            const std::string first = type_name(); std::string type;
            if (accept(":")) { local->name = first; type = type_name(); }
            else { type = first; local->name = identifier(); }
            if (type == "owned") fail("branch-local owned value requires destructor/drop lowering");
            if (type == "Array") fail("ordered owning local requires scoped region/drop lowering");
            if (type == "int") local->scalar_type = ScalarType::I64;
            else if (type == "bool") local->scalar_type = ScalarType::Bool;
            else if (type == "String" || type == "string") local->scalar_type = ScalarType::String;
            else if (scalar_alias_targets_.count(type)) local->pending_type_alias = type;
            else if (type_only_nominals_.count(type))
                fail("TYPE_ALIAS_KIND_MISMATCH: trait/interface cannot be a scalar branch local");
            else if (is_sum_name(type)) local->sum_type = type;
            else {
                if (mutable_slot && (!ordered_root || !explicit_mutable ||
                        value.name != "main" || !value.parameters.empty() ||
                        value.return_type != ScalarType::I64 || !value.return_class.empty() ||
                        value.returns_void))
                    fail("native branch-local class owner requires destructor/drop lowering");
                local->class_name = type; local->record_view = true;
                if (mutable_slot) {
                    require("="); require("rt"); require("take");
                    local->initializer = expression();
                    if (local->initializer->kind != Expression::Kind::Call)
                        fail("ordered class owner requires direct owned factory result");
                    local->explicit_factory_take = true;
                    local->assignable = false;
                    require(";");
                    class_receivers_.insert(local->name);
                    statement.branch_local = std::move(local); return statement;
                }
            }
            require("="); local->initializer = expression(); require(";");
            if (!local->class_name.empty()) class_receivers_.insert(local->name);
            statement.branch_local = std::move(local); return statement;
        };
        std::size_t statement_depth = 0;
        std::size_t active_keyword_if = 0;
        foreach_statement = [&]() {
            Lexer look = lexer_;
            const auto open = look.next(), mode = look.next(), name = look.next(), of = look.next();
            if (open.text == "(" && mode.text == "let" && name.text == "int") {
                Statement loop; loop.kind = Statement::Kind::ForIndex; loop.offset = token_.offset;
                require("for"); require("("); require("let"); require("int");
                loop.branch_local = std::make_unique<LocalBinding>();
                loop.branch_local->name = identifier(); loop.branch_local->offset = loop.offset;
                loop.branch_local->owner_mutable = true; loop.branch_local->assignable = true;
                require("="); loop.branch_local->initializer = expression(); require(";");
                loop.condition = expression(); require(";");
                if (identifier() != loop.branch_local->name) fail("native index loop must update its own counter");
                require("="); loop.loop_step = expression(); require(")"); require("{");
                loop.then_statements = branch_arm(false, false); require("}"); return loop;
            }
            if (open.text != "(" || (mode.text != "const" && mode.text != "val") ||
                    name.kind != Kind::Identifier || of.text != "of")
                fail("native realtime source loop requires verified LLVM continuation lowering");
            Statement loop;
            loop.kind = Statement::Kind::ForEach;
            loop.offset = token_.offset;
            require("for"); require("(");
            if (!accept("const")) require("val");
            loop.branch_local = std::make_unique<LocalBinding>();
            loop.branch_local->offset = token_.offset;
            loop.branch_local->name = identifier();
            require("of"); loop.expression = expression(); require(")"); require("{");
            const auto receivers = class_receivers_;
            class_receivers_.insert(loop.branch_local->name);
            loop.then_statements = branch_arm(false, false);
            class_receivers_ = receivers;
            require("}"); return loop;
        };
        scalar_loop_statement = [&]() -> Statement {
            Statement stmt;
            stmt.kind = Statement::Kind::Loop;
            stmt.offset = token_.offset;
            // Only the braced scalar island is admitted; `loop do ... done` and
            // other loop forms keep main's fail-closed continuation diagnostic.
            if (peek_next().text != "{")
                fail("native realtime source loop requires verified LLVM continuation lowering");
            require("loop"); require("{");
            if (++scalar_loop_depth > 16)
                fail("native scalar loop nesting exceeds 16");
            struct LoopDepth {
                std::size_t& depth;
                ~LoopDepth() { --depth; }
            } scoped_depth{scalar_loop_depth};
            stmt.then_statements = branch_arm(false, false);
            require("}");
            if (!native_scalar_loop_body(stmt.then_statements))
                fail("native scalar loop requires pure scalar writes and structured loop control; owner, call, suspension and cleanup are unsupported");
            const auto check_scalar_writes = [&](const auto& self,
                    const std::vector<Statement>& body) -> void {
                for (const auto& item : body) {
                    if (item.kind == Statement::Kind::ScalarWrite) {
                        const auto local = std::find_if(value.locals.begin(), value.locals.end(),
                            [&](const LocalBinding& binding) { return binding.name == item.receiver; });
                        if (local == value.locals.end() || !local->owner_mutable ||
                                local->heap_owned || local->int_array ||
                                !local->class_name.empty() ||
                                local->scalar_type != ScalarType::I64)
                            fail("native scalar loop writes require a mutable lexical int, not an owner or parameter");
                    }
                    if (!item.then_statements.empty())
                        self(self, item.then_statements);
                    if (!item.else_statements.empty())
                        self(self, item.else_statements);
                }
            };
            check_scalar_writes(check_scalar_writes, stmt.then_statements);
            return stmt;
        };
        // Only a syntactically proven terminal failure path may be emitted as a
        // guard. Never allow a fall-through branch to reach guarded code.
        std::function<bool(const std::vector<Statement>&)> guard_failure_exits;
        guard_failure_exits = [&](const std::vector<Statement>& body) -> bool {
            if (body.empty()) return false;
            const Statement& last = body.back();
            if (last.kind == Statement::Kind::Return) return true;
            if (last.kind == Statement::Kind::Conditional) {
                return !last.then_statements.empty() && !last.else_statements.empty()
                    && guard_failure_exits(last.then_statements)
                    && guard_failure_exits(last.else_statements);
            }
            return false;
        };
        // First native guest log slice: the message must be a source literal,
        // not an expression whose to_string could park or run arbitrary code.
        // Codegen requires a separately bound static (rid,sid) manifest row.
        telemetry_log_info = [&]() -> Statement {
            Statement event;
            event.kind = Statement::Kind::TelemetryLogInfo;
            event.offset = token_.offset;
            require("log"); require("."); require("info"); require("(");
            if (token_.kind != Kind::String)
                fail("native log.info requires exactly one compile-time literal");
            event.telemetry_operation = string_literal(token_.text);
            if (!telemetry::valid_native_log_literal(event.telemetry_operation)) {
                fail("native log.info literal must be 1..96 bytes without control characters");
            }
            advance();
            require(")"); require(";");
            return event;
        };

        // All keyword statement paths (including a leading return) share a
        // single fi. Nest the else edges to keep later predicates lazy.
        auto keyword_tail = [&](Statement& root, bool do_header) {
            auto* tail = &root.else_statements;
            for (std::size_t count = 0; token_.text == "elif"; ++count) {
                if (count == 16) fail("native elif chain exceeds 16 arms");
                Statement next;
                next.kind = Statement::Kind::Conditional;
                next.offset = token_.offset;
                require("elif");
                next.condition = expression();
                if (token_.text == ";") require(";");
                require(do_header ? "do" : "then");
                next.then_statements = branch_arm(false, true);
                tail->push_back(std::move(next));
                tail = &tail->back().else_statements;
            }
            const auto else_offset = token_.offset;
            if (!accept("else")) return;
            const auto same_line = [&](std::size_t from, std::size_t to) {
                return source_.substr(from, to - from).find_first_of("\r\n") == std::string_view::npos;
            };
            if (do_header && token_.text == "do" && same_line(else_offset, token_.offset)) {
                const auto next = peek_next();
                const bool nested = (next.text == "if" || next.text == "ifnot" || next.text == "unless")
                    && same_line(token_.offset, next.offset);
                if (!nested) require("do");
            }
            *tail = branch_arm(false, true);
        };

        branch_arm = [&](bool finally_scope, bool then_scope) {
            if (++statement_depth > 16) fail("native structured statement depth exceeds 16");
            struct Depth { std::size_t& n; ~Depth() { --n; } } depth{statement_depth};
            struct KeywordIfScope {
                std::size_t& depth;
                bool active;
                KeywordIfScope(std::size_t& d, bool a) : depth(d), active(a) { if (active) ++depth; }
                ~KeywordIfScope() { if (active) --depth; }
            } keyword_if{active_keyword_if, then_scope};
            struct Receivers { std::unordered_set<std::string>& target; std::unordered_set<std::string> saved;
                ~Receivers() { target = std::move(saved); } } receivers{class_receivers_, class_receivers_};
            std::vector<Statement> actions;
            while (token_.text != "}" && !(legacy_source_ && token_.text == "fi") && (!then_scope || (token_.text != "fi" && token_.text != "else" && token_.text != "elif"))) {
                if (token_.kind == Kind::End || actions.size() == 16)
                    fail("native conditional arm limit exceeded (16)");
                if (token_.text == "using" && peek_next().kind == Kind::Identifier && !finally_scope) {
                    actions.push_back(using_telemetry_span()); continue;
                }
                if (token_.text == "log" && !module_names_.count("log")) {
                    actions.push_back(telemetry_log_info()); continue;
                }
                if (token_.text == "for" && !finally_scope) {
                    actions.push_back(foreach_statement()); continue;
                }
                if (token_.text == "loop" && !finally_scope) {
                    actions.push_back(scalar_loop_statement());
                    continue;
                }
                if (token_.text == "while" || token_.text == "for" ||
                        token_.text == "loop") {
                    fail("native realtime source loop requires verified LLVM continuation lowering");
                }
                if (token_.text == "rt") {
                    advance();
                    reject_unlowered_rt_fail();
                    if (token_.text == "cooperate") {
                        throw std::runtime_error(
                            "native rt cooperate requires verified heap-owned continuation lowering"
                            " at byte " + std::to_string(token_.offset));
                    }
                    fail("unsupported native runtime operation in conditional arm");
                }
                if (token_.text == "do" && !finally_scope) {
                    const std::string next(peek_next().text);
                    if (next == "match" || next == "switch") {
                        actions.push_back(dispatch_statement());
                        continue;
                    }
                }
                Statement statement;
                statement.offset = token_.offset;
                if (token_.text == "guard" && !finally_scope) {
                    const auto offset = token_.offset;
                    require("guard");
                    // No implicit Option payload projection until ownership-aware narrowing exists.
                    {
                        Lexer probe = lexer_;
                        std::string previous(token_.text);
                        for (std::size_t budget = 0; budget < 256; ++budget) {
                            const Token candidate = probe.next();
                            if (candidate.kind == Kind::End || candidate.text == "{") break;
                            if (previous == "is" && candidate.text == "Some")
                                fail("native guard is Some requires ownership-aware Option narrowing");
                            previous = std::string(candidate.text);
                        }
                    }
                    auto predicate = expression();
                    while (accept(",")) {
                        auto combined = make_expression(Expression::Kind::LogicalAnd, offset);
                        combined->left = std::move(predicate);
                        combined->right = expression();
                        predicate = std::move(combined);
                    }
                    require("{");
                    auto failure = branch_arm(false, false);
                    require("}");
                    if (!guard_failure_exits(failure))
                        fail("AttoLang guard failure block must terminate on every path");
                    if (!then_scope && (token_.text == "else" || token_.text == "fi"))
                        fail("AttoLang guard has no else or fi");
                    Statement inverted;
                    inverted.kind = Statement::Kind::Conditional; inverted.offset = offset;
                    inverted.condition = make_expression(Expression::Kind::LogicalNot, offset);
                    inverted.condition->left = std::move(predicate);
                    inverted.then_statements = std::move(failure);
                    actions.push_back(std::move(inverted));
                    continue;
                }
                const bool explicit_do_if = token_.text == "do" &&
                    (peek_next().text == "if" || peek_next().text == "ifnot" || peek_next().text == "unless");
                if ((token_.text == "if" || token_.text == "ifnot" || token_.text == "unless" || explicit_do_if)
                        && !finally_scope) {
                    if (explicit_do_if) require("do");
                    const bool negated = token_.text == "ifnot" || token_.text == "unless";
                    advance();
                    statement.kind = Statement::Kind::Conditional;
                    statement.condition = expression();
                    if (negated) {
                        auto inverted = make_expression(Expression::Kind::LogicalNot, statement.offset);
                        inverted->left = std::move(statement.condition);
                        statement.condition = std::move(inverted);
                    }
                    const bool do_header = token_.text == "do" || (token_.text == ";" && peek_next().text == "do");
                    const bool then_form = accept_keyword_if_header();
                    if (explicit_do_if && (!then_form || do_header))
                        fail("do if/ifnot/unless requires 'then' and a final 'fi'");
                    if (then_form) {
                        statement.then_statements = branch_arm(false, true);
                        keyword_tail(statement, do_header);
                    } else {
                        require("{"); statement.then_statements = branch_arm(false, false); close_brace_arm();
                        if (accept("else")) { require("{"); statement.else_statements = branch_arm(false, false); close_brace_arm(); }
                    }
                    close_conditional(then_form, active_keyword_if);
                    actions.push_back(std::move(statement)); continue;
                }
                if ((token_.text == "break" || token_.text == "continue") &&
                        scalar_loop_depth > 0 && !finally_scope) {
                    statement.kind = token_.text == "break"
                        ? Statement::Kind::Break : Statement::Kind::Continue;
                    advance(); require(";");
                    actions.push_back(std::move(statement));
                    continue;
                }
                if ((token_.text == "break" || token_.text == "continue") && !finally_scope)
                    fail("native break/continue in conditional arms requires verified loop continuation lowering");
                if (finally_scope && ((token_.text == "return" || token_.text == "^") ||
                        token_.text == "break" || token_.text == "continue"))
                    fail("return/break/continue cannot escape finally; finally is cleanup-only");
                if (finally_scope && (token_.text == "defer" || token_.text == "try"))
                    fail("native finally nested defer/try requires scoped cleanup lowering");
                if (accept_return_marker()) {
                    if (!value.return_class.empty()) fail("structured class return requires ownership-aware exit lowering");
                    statement.kind = Statement::Kind::Return;
                    if (!value.returns_void) statement.expression = return_expression();
                    if (!accept(";") && token_.text != "}"
                            && (!then_scope || (token_.text != "fi" && token_.text != "else" && token_.text != "elif")))
                        fail("native return requires ';' or a closing block delimiter");
                    actions.push_back(std::move(statement));
                    if (token_.text != "}" && (!then_scope || (token_.text != "fi" && token_.text != "else" && token_.text != "elif")))
                        fail("native statement follows terminal return");
                    continue;
                }
                if (token_.text == "const" || token_.text == "val" || token_.text == "let" ||
                        token_.text == "int" || token_.text == "bool" ||
                        token_.text == "string" || token_.text == "String") {
                    actions.push_back(scoped_local(false));
                    continue;
                }
                if (at_literal_transfer_set()) {
                    actions.push_back(literal_transfer_set());
                    continue;
                }
                // Contextual `set name = expr` shares the existing scalar-write checks.
                // A callable named set(...) and legacy statement forms are unchanged.
                if (token_.text == "set" && peek_next().kind == Kind::Identifier) {
                    advance();
                    statement.kind = Statement::Kind::ScalarWrite;
                    statement.receiver = identifier();
                    require("=");
                    statement.expression = expression();
                    require(";");
                    actions.push_back(std::move(statement));
                    continue;
                }
                auto target = primary();
                Expression::Kind compound_kind = Expression::Kind::ShiftLeft;
                if (target->kind == Expression::Kind::Variable && token_.text == "^^=") {
                    const auto offset = token_.offset;
                    advance();
                    statement.kind = Statement::Kind::ScalarWrite;
                    statement.receiver = target->name;
                    auto rhs = make_expression(Expression::Kind::BitXor, offset);
                    rhs->left = std::move(target);
                    rhs->right = expression();
                    statement.expression = std::move(rhs);
                } else if (target->kind == Expression::Kind::Variable && accept_compound_shift(compound_kind)) {
                    // atto-spec bitwise-and-stream-operators-v1: `x <<<= n`, `x >>>= n`,
                    // `x ashr= n` are `x = x op n` on a scalar local; the existing
                    // ScalarWrite mutability/type checks and checked shift lowering apply.
                    const auto offset = target->offset;
                    statement.kind = Statement::Kind::ScalarWrite;
                    statement.receiver = target->name;
                    auto rhs = make_expression(compound_kind, offset);
                    rhs->left = std::move(target);
                    rhs->right = expression();
                    statement.expression = std::move(rhs);
                } else if (target->kind == Expression::Kind::Variable && accept("=")) {
                    statement.kind = Statement::Kind::ScalarWrite;
                    statement.receiver = target->name; statement.expression = expression();
                } else if (target->kind == Expression::Kind::Field && accept("=")) {
                    if (!target->left || target->left->kind != Expression::Kind::Variable)
                        fail("native conditional requires named class field");
                    statement.kind = Statement::Kind::FieldWrite;
                    statement.receiver = target->left->name;
                    statement.field = target->name;
                    statement.expression = expression();
                } else if (target->kind == Expression::Kind::Call ||
                           target->kind == Expression::Kind::ArrayCall || target->kind == Expression::Kind::Console) {
                    statement.kind = Statement::Kind::Call;
                    statement.expression = std::move(target);
                } else {
                    fail("native conditional arm requires field assignment or direct call");
                }
                require(";");
                actions.push_back(std::move(statement));
            }
            return actions;
        };
        dispatch_statement = [&]() {
            const auto offset = token_.offset;
            require("do");
            const bool is_match = accept("match");
            if (!is_match) require("switch");

            const bool delimited = accept("|");
            auto subject = expression();
            const std::string scalar_subject_name = subject->kind == Expression::Kind::Variable
                ? subject->name : std::string{};
            if (delimited) require("|");
            if (!native_pure_scalar_tree(*subject))
                fail("native procedural dispatch subject must be a replay-safe scalar expression");
            if (is_match || delimited) require("over");

            // Delimited procedural dispatch owns a single inferred scalar
            // snapshot, initialized before dispatch even for default-only
            // arms. Keep legacy structural dispatch on its existing path.
            // The name cannot be spelled by a source identifier.
            std::unique_ptr<LocalBinding> snapshot;
            if (delimited) {
                if (subject->kind == Expression::Kind::Variable &&
                        class_receivers_.count(subject->name))
                    fail("native delimited procedural dispatch requires a scalar subject");
                snapshot = std::make_unique<LocalBinding>();
                snapshot->name = "$dispatch." + std::to_string(offset);
                snapshot->offset = offset;
                snapshot->inferred_scalar = true;
                snapshot->initializer = std::move(subject);
                subject = make_expression(Expression::Kind::Variable, offset);
                subject->name = snapshot->name;
            }
            auto scoped_dispatch = [&](Statement inner) -> Statement {
                if (!snapshot) return inner;
                Statement scope;
                scope.kind = Statement::Kind::Conditional;
                scope.offset = offset;
                scope.condition = make_expression(Expression::Kind::Boolean, offset);
                scope.condition->boolean = true;
                Statement init;
                init.kind = Statement::Kind::ScopedLocal;
                init.offset = offset;
                init.branch_local = std::move(snapshot);
                scope.then_statements.push_back(std::move(init));
                scope.then_statements.push_back(std::move(inner));
                return scope;
            };

            struct Arm {
                std::unique_ptr<Expression> condition;
                std::vector<Statement> body;
            };
            std::vector<Arm> arms;
            std::vector<Statement> fallback;
            bool has_fallback = false;
            std::unordered_set<std::string> seen;
            std::string structural_field;
            // Initial colon profile: delimited scalar switch with one explicit
            // return per arm. Reuse ordinary checked Return and Conditional AST.
            // Keep existing arrow suites and the match path unchanged.
            int switch_arm_style = 0;
            auto switch_body = [&](bool predicate) -> std::vector<Statement> {
                const bool colon = accept(":");
                const int style = colon ? 2 : 1;
                if (switch_arm_style && switch_arm_style != style)
                    fail("native scalar switch cannot mix colon and arrow suites");
                switch_arm_style = style;
                if (!colon) {
                    if (predicate) fail("native scalar predicate case requires a colon suite");
                    require("->"); require("{");
                    auto body = branch_arm(false, false); require("}");
                    return body;
                }
                if (!delimited) fail("native colon switch requires a delimited scalar subject");
                Statement statement;
                statement.offset = token_.offset;
                if (!accept_return_marker())
                    fail("native colon switch currently requires one explicit return per case");
                if (!value.return_class.empty())
                    fail("structured class return requires ownership-aware exit lowering");
                statement.kind = Statement::Kind::Return;
                if (!value.returns_void) statement.expression = expression();
                require(";");
                if (token_.text != "case" && token_.text != "default" && token_.text != "end")
                    fail("native colon switch currently requires one explicit return per case");
                std::vector<Statement> body;
                body.push_back(std::move(statement));
                return body;
            };

            while (token_.text != "end") {
                if (arms.size() + (has_fallback ? 1u : 0u) >= 32)
                    fail("native procedural dispatch arm limit exceeded (32)");

                if (is_match) {
                    if (delimited && has_fallback)
                        fail("native delimited match fallback must be last");
                    // All three spellings designate one fallback, evaluated after concrete arms.
                    const bool bare_default = accept("default");
                    if (!bare_default) require("on");
                    if (bare_default || accept("default") || accept("_")) {
                        if (has_fallback)
                            fail("native do match can contain only one default arm");
                        if (token_.text == "when" || token_.text == "as")
                            fail("native do match default arm cannot have a guard or binding");
                        require("->"); require("{");
                        fallback = branch_arm(false, false); require("}");
                        has_fallback = true;
                        continue;
                    }
                    if (token_.text == "struct" ||
                            (token_.text == "structural" && peek_next().text != "~"))
                        fail("native structural match expression requires verified shape-pattern lowering");
                    if (token_.text == "structural") {
                        auto field_test = checked_native_structural_field_test(*subject);
                        if (!structural_field.empty() &&
                                structural_field != field_test.field) {
                            fail("native ordinary structural match cannot prove differently named field arms disjoint");
                        }
                        structural_field = field_test.field;
                        if (!seen.insert("field:" + field_test.field + ":" + field_test.key).second) {
                            fail("duplicate native structural field match pattern");
                        }
                        require("->"); require("{");
                        Arm arm;
                        arm.condition = std::move(field_test.condition);
                        arm.body = branch_arm(false, false); require("}");
                        arms.push_back(std::move(arm));
                        continue;
                    }
                    if (subject->kind == Expression::Kind::Variable &&
                            class_literal_locals_.count(subject->name)) {
                        fail("native class match requires explicit checked structural field patterns");
                    }
                    if (token_.text == "~")
                        fail("native structural field pattern requires checked typed aggregate lowering");
                    auto constant = expression();
                    const std::string key = native_dispatch_constant_key(*constant);
                    if (key.empty())
                        fail("native scalar do match supports literal patterns or '_'");
                    if (!seen.insert(key).second)
                        fail("duplicate native do match pattern");
                    if (token_.text == "as" || token_.text == "when")
                        fail("native scalar do match binding/guard patterns require dedicated pattern lowering");
                    require("->"); require("{");
                    Arm arm;
                    arm.condition = native_dispatch_equal(*subject, *constant);
                    arm.body = branch_arm(false, false); require("}");
                    arms.push_back(std::move(arm));
                    continue;
                }

                if (accept("case")) {
                    if (has_fallback)
                        fail("native do switch case cannot appear after default");
                    std::unique_ptr<Expression> condition;
                    bool predicate = false;
                    do {
                        auto constant = expression();
                        const std::string key = native_dispatch_constant_key(*constant);
                        if (key.empty()) {
                            using K = Expression::Kind;
                            const auto kind = constant->kind;
                            const bool relational = kind == K::Less || kind == K::LessEqual
                                || kind == K::Greater || kind == K::GreaterEqual;
                            // Only a single direct named subject compared with a
                            // signed integer literal. Replace the source read by
                            // the existing once-initialized snapshot; never infer
                            // predicate mode from an arbitrary boolean expression.
                            if (!delimited || condition || scalar_subject_name.empty()
                                || !relational || !constant->left || !constant->right
                                || constant->left->kind != K::Variable
                                || constant->left->name != scalar_subject_name
                                || native_dispatch_constant_key(*constant->right).rfind("int:", 0) != 0
                                || token_.text != ":")
                                fail("native do switch case must be a scalar compile-time constant or direct colon subject comparison");
                            constant->left = clone_native_expression(*subject);
                            condition = std::move(constant);
                            predicate = true;
                            break;
                        }
                        if (!seen.insert(key).second)
                            fail("duplicate native do switch case");
                        condition = native_dispatch_or(
                            std::move(condition),
                            native_dispatch_equal(*subject, *constant),
                            constant->offset);
                    } while (accept(","));
                    Arm arm;
                    arm.condition = std::move(condition);
                    arm.body = switch_body(predicate);
                    arms.push_back(std::move(arm));
                    continue;
                }
                if (accept("default")) {
                    if (has_fallback)
                        fail("native do switch can contain only one default arm");
                    fallback = switch_body(false);
                    has_fallback = true;
                    continue;
                }
                fail("expected dispatch arm or 'end' in native procedural dispatch");
            }
            require("end");
            if (delimited) accept(";");

            if (arms.empty()) {
                if (!has_fallback)
                    fail("native procedural dispatch requires at least one arm");
                Statement unconditional;
                unconditional.kind = Statement::Kind::Conditional;
                unconditional.offset = offset;
                unconditional.condition = make_expression(
                    Expression::Kind::Boolean, offset);
                unconditional.condition->boolean = true;
                unconditional.then_statements = std::move(fallback);
                return scoped_dispatch(std::move(unconditional));
            }

            std::vector<Statement> tail = std::move(fallback);
            for (auto it = arms.rbegin(); it != arms.rend(); ++it) {
                Statement conditional;
                conditional.kind = Statement::Kind::Conditional;
                conditional.offset = offset;
                conditional.condition = std::move(it->condition);
                conditional.then_statements = std::move(it->body);
                conditional.else_statements = std::move(tail);
                tail.clear();
                tail.push_back(std::move(conditional));
            }
            return scoped_dispatch(std::move(tail.front()));
        };
        // Strict first native AOT scope slice. The compiler owns the span
        // token; it is never a scalar local, closure capture, actor message,
        // pointer or portable class instance. Full native ScopedResource and
        // suspending scope protocols are not certified by this parser.
        using_telemetry_span = [&]() -> Statement {
            Statement scope;
            scope.kind = Statement::Kind::UsingTelemetrySpan;
            scope.offset = token_.offset;
            require("using"); require("telemetry"); require(".");
            require("span"); require("(");
            // Macro arguments are expanded by the ordinary expression parser
            // before admission. Only a literal may reach the tracing ABI.
            if (token_.kind != Kind::String && !macro_invocation_ahead())
                fail("native using telemetry.span requires one compile-time string literal operation name");
            auto operation = expression();
            if (operation->kind != Expression::Kind::String)
                fail("native using telemetry.span requires one compile-time string literal operation name");
            scope.telemetry_operation = std::move(operation->name);
            if (!telemetry::valid_native_span_literal(scope.telemetry_operation))
                fail("native telemetry span name requires 1..256 UTF-8 bytes without control characters");
            require(")"); require("as");
            scope.receiver = identifier();
            if (scope.receiver == "_" || active_trace_aliases.count(scope.receiver)
                    || std::any_of(value.parameters.begin(), value.parameters.end(),
                        [&](const Parameter& p) { return p.name == scope.receiver; })
                    || std::any_of(value.locals.begin(), value.locals.end(),
                        [&](const LocalBinding& local) { return local.name == scope.receiver; }))
                fail("native telemetry span alias shadows an active or existing owner");
            require("{");
            active_trace_aliases.insert(scope.receiver);
            scope.then_statements = branch_arm(false, false);
            active_trace_aliases.erase(scope.receiver);
            require("}");

            // Do not accidentally admit aliases by treating them as i64,
            // nor leak the scope through a call/return/borrow/assignment.
            // This recursively scans every reachable expression/statement,
            // including nested conditionals and scope bodies.
            auto references = [&](const auto& self, const Expression* expr) -> bool {
                if (!expr) return false;
                if (expr->kind == Expression::Kind::Variable
                        && expr->name == scope.receiver) return true;
                if (self(self, expr->left.get()) || self(self, expr->right.get())
                        || self(self, expr->condition.get())
                        || self(self, expr->condition_lhs.get())
                        || self(self, expr->condition_rhs.get())
                        || self(self, expr->when_true.get())
                        || self(self, expr->when_false.get())) return true;
                for (const auto& arg : expr->arguments)
                    if (self(self, arg.get())) return true;
                return false;
            };
            auto leaks = [&](const auto& self, const Statement& stmt) -> bool {
                if (stmt.receiver == scope.receiver
                        || references(references, stmt.expression.get())
                        || references(references, stmt.condition.get())
                        || references(references, stmt.condition_lhs.get())
                        || references(references, stmt.condition_rhs.get())
                        || references(references, stmt.loop_step.get())
                        || references(references, stmt.array_commit_length.get())
                        || (stmt.branch_local
                            && (stmt.branch_local->name == scope.receiver
                                || references(references, stmt.branch_local->initializer.get()))))
                    return true;
                for (const auto& arg : stmt.array_commit_values)
                    if (references(references, arg.get())) return true;
                for (const auto& inner : stmt.then_statements)
                    if (self(self, inner)) return true;
                for (const auto& inner : stmt.else_statements)
                    if (self(self, inner)) return true;
                return false;
            };
            for (const auto& inner : scope.then_statements)
                if (leaks(leaks, inner))
                    fail("native telemetry SpanScope handle is opaque and cannot escape or be referenced");
            return scope;
        };

        bool return_guards_started = false;
        bool terminal_try_finally = false;
        std::size_t branch_count = 0;
        // Legacy guards are emitted after the statement list. When the next
        // conditional needs structured CFG, move the preceding guards into
        // that list in source order instead of allowing it to leapfrog them.
        // Restrict this bridge to closed, non-owning scalar free functions.
        auto promote_scalar_return_guards = [&]() {
            if (!return_guards_started) return;
            if (!owner.empty() || value.returns_void ||
                    value.return_type != ScalarType::I64 || !value.return_class.empty() ||
                    !value.return_sum.empty() || !value.pending_return_type_alias.empty() ||
                    !value.generic_parameters.empty() || value.has_declared_effects ||
                    value.async_source_i64 || terminal_try_finally || value.scalar_while ||
                    value.bounded_actor_churn || !value.locals.empty() ||
                    !value.statements.empty() || !value.actor_actions.empty() ||
                    !value.actor_spawns.empty() || !value.actor_sends.empty() ||
                    !value.actor_stops.empty() || !value.actor_field_writes.empty() ||
                    !value.source_tasks.empty() || !value.future_pipelines.empty() ||
                    !value.actor_task_await_name.empty() || !value.ready_future_actor.empty() ||
                    value.ready_await_form != NativeAwaitForm::None || value.caught_throw_value ||
                    !value.caught_throw_defers.empty() || !value.catch_binding.empty() ||
                    value.foreign_import || value.native_internal || !value.c_export_u32_symbol.empty() ||
                    !value.ready_future_name.empty() || !value.ready_await_actor.empty() ||
                    !value.done_await_actor.empty() ||
                    !std::all_of(value.parameters.begin(), value.parameters.end(),
                        [](const Parameter& p) {
                            return p.mode == Parameter::Mode::Value &&
                                p.class_name.empty() && p.sum_type.empty() &&
                                p.generic_type.empty() && p.pending_type_alias.empty() &&
                                (p.scalar_type == ScalarType::I64 ||
                                 p.scalar_type == ScalarType::Bool);
                        }))
                fail("native conditional statements cannot follow return guards in this context");
            for (const auto& g : value.early_returns)
                if (!g.condition || !g.result || g.return_on_false || g.lhs || g.rhs)
                    fail("native mixed conditional requires ordinary true-arm return guards");
            if (value.early_returns.size() > 128 - branch_count)
                fail("native conditional CFG limit exceeded (128)");
            for (auto& g : value.early_returns) {
                Statement conditional;
                conditional.kind = Statement::Kind::Conditional;
                conditional.offset = g.offset;
                conditional.condition = std::move(g.condition);
                Statement terminal;
                terminal.kind = Statement::Kind::Return;
                terminal.offset = g.offset;
                terminal.expression = std::move(g.result);
                conditional.then_statements.push_back(std::move(terminal));
                value.statements.push_back(std::move(conditional));
                ++branch_count;
            }
            value.early_returns.clear();
            return_guards_started = false;
        };
        while ((token_.text != "return" && token_.text != "^")) {
            if (token_.text == "do") {
                Lexer next = lexer_;
                const auto first = next.next().text;
                if ((first == "nb" || first == "task") && next.next().text == "{")
                    fail("native execution task lowering unsupported: Task block capture ownership, scheduler and cancellation required");
            }
            if (token_.text == "^?" || token_.text == "return?" ||
                    token_.text == "^?=" || token_.text == "return?=") {
                // Closed i64/bool lexical callable slice only. Never reinterpret
                // tagged/owned/effectful or local-result control as scalar return.
                if (!owner.empty() || value.returns_void || !value.return_class.empty() ||
                        !value.return_sum.empty() || !value.pending_return_type_alias.empty() ||
                        !value.generic_parameters.empty() || (value.return_type != ScalarType::I64 &&
                        value.return_type != ScalarType::Bool) ||
                        value.has_declared_effects || terminal_try_finally ||
                        return_guards_started || value.scalar_while)
                    fail("conditional return requires closed scalar lexical callable lowering");
                if (++branch_count > 128) fail("native conditional return branch limit exceeded");
                const auto offset = token_.offset;
                const bool explicit_selector = token_.text.back() == '=';
                advance();
                const bool returns_bool = value.return_type == ScalarType::Bool;
                std::vector<std::int64_t> selectors;
                if (explicit_selector) {
                    const bool list = accept("[");
                    do {
                        std::int64_t selector;
                        if (returns_bool) {
                            if (accept("true")) selector = 1;
                            else if (accept("false")) selector = 0;
                            else fail("conditional return bool selector requires a bool literal");
                        } else selector = signed_integer_literal();
                        if (selectors.size() >= 64 ||
                                std::find(selectors.begin(), selectors.end(), selector) != selectors.end())
                            fail("conditional return duplicate selector or selector limit");
                        selectors.push_back(selector);
                    } while (list && accept(","));
                    if (list) require("]");
                }
                auto operand = expression();
                require(";");
                // A typed source-inaccessible branch-local captures exactly
                // one operand evaluation. All comparisons and success return
                // read that slot; rejection exits the lexical scope normally.
                const std::string slot = "$conditional-return." + std::to_string(offset);
                auto read_slot = [&]() {
                    auto e = make_expression(Expression::Kind::Variable, offset);
                    e->name = slot;
                    return e;
                };
                auto literal = [&](std::int64_t v) {
                    auto e = make_expression(returns_bool ? Expression::Kind::Boolean :
                        Expression::Kind::Integer, offset);
                    if (returns_bool) e->boolean = v != 0;
                    else e->integer = v;
                    return e;
                };
                auto compare = [&](Expression::Kind kind, std::int64_t v) {
                    auto e = make_expression(kind, offset);
                    e->left = read_slot();
                    e->right = literal(v);
                    return e;
                };
                Statement scope;
                scope.kind = Statement::Kind::Conditional;
                scope.offset = offset;
                scope.condition = make_expression(Expression::Kind::Boolean, offset);
                scope.condition->boolean = true;
                Statement binding;
                binding.kind = Statement::Kind::ScopedLocal;
                binding.offset = offset;
                binding.branch_local = std::make_unique<LocalBinding>();
                binding.branch_local->name = slot;
                binding.branch_local->offset = offset;
                binding.branch_local->scalar_type = value.return_type;
                binding.branch_local->initializer = std::move(operand);
                scope.then_statements.push_back(std::move(binding));
                Statement conditional;
                conditional.kind = Statement::Kind::Conditional;
                conditional.offset = offset;
                if (!explicit_selector) {
                    conditional.condition = returns_bool ? read_slot() : compare(Expression::Kind::NotEqual, 0);
                } else {
                    // Balanced tree bounds membership depth at 64 selectors.
                    // Leaves compare only a single typed saved operand.
                    auto membership = [&](auto&& self, std::size_t start, std::size_t count)
                            -> std::unique_ptr<Expression> {
                        if (count == 1) return compare(Expression::Kind::Equal, selectors[start]);
                        const auto left = count / 2;
                        auto combined = make_expression(Expression::Kind::LogicalOr, offset);
                        combined->left = self(self, start, left);
                        combined->right = self(self, start + left, count - left);
                        return combined;
                    };
                    conditional.condition = membership(membership, 0, selectors.size());
                }
                Statement terminal;
                terminal.kind = Statement::Kind::Return;
                terminal.offset = offset;
                terminal.expression = read_slot();
                conditional.then_statements.push_back(std::move(terminal));
                scope.then_statements.push_back(std::move(conditional));
                value.statements.push_back(std::move(scope));
                continue;
            }
            if (token_.text == "while" && !experimental_rt_scalar_loop_ && [&] {
                Lexer look = lexer_;
                auto first = look.next();
                if (first.text == "(") first = look.next();
                if (first.kind != Kind::Identifier || look.next().text != "<") return false;
                (void)look.next();
                auto delimiter = look.next().text;
                if (delimiter == ")") delimiter = look.next().text;
                if (delimiter != "{" && delimiter != "do") return false;
                const auto binding = look.next().text;
                if (binding != "const" && binding != "val" && binding != "let") return false;
                return look.next().kind == Kind::Identifier && look.next().text == "=" && look.next().text == "spawn";
            }()) {
                // A narrow native CFG vertical slice: one scoped actor lifetime
                // per iteration, closed by a synchronous physical stop/join.
                // This deliberately does not permit actor refs, loans or
                // continuations to cross an asynchronous loop back-edge.
                if (!owner.empty() || relative_import_unit_ || terminal_try_finally || return_guards_started ||
                        value.bounded_actor_churn || value.scalar_while ||
                        value.name != "main" || !value.exported ||
                        !value.parameters.empty() || value.returns_void ||
                        value.return_type != ScalarType::I64 ||
                        value.locals.size() != 1 ||
                        !value.statements.empty() || !value.early_returns.empty() ||
                        !value.actor_spawns.empty() || !value.actor_actions.empty() ||
                        !value.actor_field_writes.empty() ||
                        !value.source_tasks.empty() || !value.future_pipelines.empty() ||
                        !value.ready_await_actor.empty() ||
                        !value.done_await_actor.empty() ||
                        value.has_declared_effects)
                    fail("bounded actor churn requires isolated zero-argument pub int main");
                const LocalBinding& local = value.locals.front();
                if (!(local.assignable || local.owner_mutable) ||
                        local.heap_owned || local.int_array ||
                        !local.class_name.empty() || local.scalar_type != ScalarType::I64 ||
                        !local.initializer ||
                        local.initializer->kind != Expression::Kind::Integer)
                    fail("bounded actor churn requires one mutable scalar int counter");
                auto loop = std::make_unique<BoundedActorChurnLoop>();
                loop->counter = local.name;
                loop->initial = local.initializer->integer;
                require("while");
                const bool parenthesized = accept("(");
                if (identifier() != loop->counter)
                    fail("bounded actor churn condition must use the unique counter");
                require("<");
                loop->upper_bound = integer_literal();
                if (parenthesized) require(")");
                const bool braced = accept("{");
                if (!braced) require("do");
                if (!(accept("const") || accept("val") || accept("let")))
                    fail("bounded actor churn requires a fresh scoped actor binding");
                loop->worker.offset = token_.offset;
                loop->worker.name = identifier();
                if (loop->worker.name == loop->counter)
                    fail("bounded actor churn actor ref shadows the loop counter");
                require("=");
                require("spawn");
                loop->worker.actor_type = identifier();
                require("(");
                require(")");
                require(";");
                loop->worker.declared_type.kind = SourceType::Kind::ActorRef;
                loop->worker.declared_type.argument = loop->worker.actor_type;
                // Terminal stop is the only admitted actor effect in this v1
                // block; it waits for the actual actor VM and heap to retire.
                // Send/await/throw/return/escape cannot be silently lowered.
                require("stop");
                if (identifier() != loop->worker.name)
                    fail("bounded actor churn must stop its exact scoped actor");
                require(";");
                if (identifier() != loop->counter)
                    fail("bounded actor churn must increment its unique counter");
                require("=");
                if (identifier() != loop->counter)
                    fail("bounded actor churn increment must read its unique counter");
                require("+");
                if (integer_literal() != 1)
                    fail("bounded actor churn increment must be exactly one");
                require(";");
                if (braced) require("}");
                else if (!accept("done")) require("end");
                if (loop->initial < 0 || loop->upper_bound < loop->initial ||
                        loop->upper_bound > 1024)
                    fail("bounded actor churn count must be within 0..1024");
                value.bounded_actor_churn = std::move(loop);
                if (token_.text != "return" && token_.text != "^")
                    fail("bounded actor churn must be followed by one scalar return");
                continue;
            }
            if (token_.text == "while" && experimental_rt_scalar_loop_) {
                if (value.scalar_while || value.locals.size() != 1 ||
                        !value.statements.empty() || !value.early_returns.empty() ||
                        !value.actor_spawns.empty() || !value.actor_actions.empty() ||
                        value.has_declared_effects || !value.parameters.empty() ||
                        value.returns_void)
                    fail("experimental scalar loop requires one local and no effects");
                const LocalBinding& local = value.locals.front();
                if (!local.owner_mutable || local.heap_owned || local.int_array ||
                        !local.class_name.empty() || !local.initializer ||
                        local.initializer->kind != Expression::Kind::Integer)
                    fail("experimental scalar loop requires val scalar integer initializer");
                auto loop = std::make_unique<ScalarWhileLoop>();
                loop->counter = local.name;
                loop->initial = local.initializer->integer;
                require("while");
                require("(");
                if (identifier() != loop->counter)
                    fail("experimental scalar loop condition must read its counter");
                require("<");
                loop->upper_bound = integer_literal();
                require(")");
                require("{");
                if (identifier() != loop->counter)
                    fail("experimental scalar loop must update its counter");
                require("=");
                if (identifier() != loop->counter)
                    fail("experimental scalar loop cannot read another owner");
                require("+");
                if (integer_literal() != 1)
                    fail("experimental scalar loop increment must be exactly one");
                require(";");
                require("}");
                if (loop->initial < 0 || loop->upper_bound < loop->initial ||
                        loop->upper_bound > 1000000000LL)
                    fail("experimental scalar loop requires bounded nonnegative i64 range");
                value.scalar_while = std::move(loop);
                if ((token_.text != "return" && token_.text != "^"))
                    fail("experimental scalar loop must be followed by a single return");
                continue;
            }
            if (token_.text == "for") {
                if (terminal_try_finally || return_guards_started)
                    fail("native for-of cannot enter protected/return-guard scope");
                value.statements.push_back(foreach_statement()); continue;
            }
            if (token_.text == "loop") {
                if (terminal_try_finally || return_guards_started)
                    fail("native scalar loops cannot enter protected or return-guard scope");
                value.statements.push_back(scalar_loop_statement());
                continue;
            }
            if (token_.text == "while" || token_.text == "for") {
                fail("native realtime source loop requires verified LLVM continuation lowering");
            }
            if (token_.text == "try") {
                if (terminal_try_finally || return_guards_started)
                    fail("native terminal try/finally must be a single return-only scope");
                terminal_try_finally = true;
                require("try");
                require("{");
                if (token_.text == "defer" || token_.text == "throw") {
                    // Guest exceptional operands must be owned, non-null
                    // canonical std/error.Error values. The historical i64
                    // payload path has no nominal Error proof or typed unwind.
                    // Reject before building exceptional IR; catch does not
                    // grant permission to throw an arbitrary scalar. Throw
                    // directly: fail() maps a current `throw` token to main's
                    // generic exceptional-control boundary diagnostic.
                    throw std::runtime_error(
                        "native caught throw requires canonical std/error.Error; "
                        "typed exceptional lowering unsupported at byte " +
                        std::to_string(token_.offset));
                }
                continue;
            }
            // Instance void methods may have empty bodies or fall through,
            // just as in the Java reference frontend. The native entrypoint
            // also retains its existing implicit-success fallthrough. Non-void
            // functions continue to require an explicit final return.
            if (token_.text == "}" && value.returns_void &&
                    ((!owner.empty()) || (value.name == "main" && value.parameters.empty()))) {
                require("}");
                return value;
            }
            if (token_.kind == Kind::End || token_.text == "}") {
                if (return_guards_started) fail("expected 'return'");
                // Definite return as in the Java reference: a final
                // `if c then return a; else S...; return b; fi`. The then-arm always
                // returns, so this is exactly `if c then return a; fi S...; return b;`:
                // hoist the else arm and use its return as the function result.
                if (!value.returns_void && !value.statements.empty() && !terminal_try_finally) {
                    Statement& last = value.statements.back();
                    // The existing structured-return emitter joins real return
                    // edges through a cleanup snapshot. Preserve nested terminal
                    // conditionals rather than hoisting an arm across its scope.
                    if (last.kind == Statement::Kind::Conditional &&
                            value.return_class.empty() &&
                            value.return_type == ScalarType::I64 &&
                            guard_failure_exits(value.statements)) {
                        require("}");
                        return value;
                    }
                    if (last.kind == Statement::Kind::Conditional &&
                            last.then_statements.size() == 1 &&
                            last.then_statements.front().kind == Statement::Kind::Return &&
                            !last.else_statements.empty() &&
                            last.else_statements.back().kind == Statement::Kind::Return &&
                            last.else_statements.back().expression) {
                        auto tail = std::move(last.else_statements);
                        last.else_statements.clear();
                        value.result = std::move(tail.back().expression);
                        tail.pop_back();
                        for (auto& statement : tail) value.statements.push_back(std::move(statement));
                        require("}");
                        return value;
                    }
                }
                fail("missing final return");
            }
            // The initial native finally slice admits only guarded returns
            // and a terminal return in the protected region. No potentially
            // throwing calls, nested effects or suspension can be skipped.
            const bool protected_do_if = terminal_try_finally && token_.text == "do" &&
                (peek_next().text == "if" || peek_next().text == "ifnot" || peek_next().text == "unless");
            if (terminal_try_finally && token_.text != "if" && token_.text != "ifnot" &&
                    token_.text != "unless" && !protected_do_if)
                fail("native terminal try supports only return guards and final return");
            if (token_.text == "do") {
                const std::string next(peek_next().text);
                if (next == "match" || next == "switch") {
                    if (return_guards_started)
                        fail("native procedural dispatch cannot follow return guards");
                    value.statements.push_back(dispatch_statement());
                    continue;
                }
            }
            if (token_.text == "guard") {
                if (terminal_try_finally)
                    fail("native protected guard requires verified cleanup-aware lowering");
                if (return_guards_started)
                    fail("native guard cannot follow legacy return guards");
                const auto offset = token_.offset;
                require("guard");
                // No implicit Option payload projection until ownership-aware narrowing exists.
                {
                    Lexer probe = lexer_;
                    std::string previous(token_.text);
                    for (std::size_t budget = 0; budget < 256; ++budget) {
                        const Token candidate = probe.next();
                        if (candidate.kind == Kind::End || candidate.text == "{") break;
                        if (previous == "is" && candidate.text == "Some")
                            fail("native guard is Some requires ownership-aware Option narrowing");
                        previous = std::string(candidate.text);
                    }
                }
                auto predicate = expression();
                while (accept(",")) {
                    auto combined = make_expression(Expression::Kind::LogicalAnd, offset);
                    combined->left = std::move(predicate);
                    combined->right = expression();
                    predicate = std::move(combined);
                }
                require("{");
                if (++branch_count > 128) fail("native structured guard limit exceeded (128)");
                auto failure = branch_arm(false, false);
                require("}");
                if (!guard_failure_exits(failure))
                    fail("AttoLang guard failure block must terminate on every path");
                if (token_.text == "else" || token_.text == "fi")
                    fail("AttoLang guard has no else or fi");
                Statement inverted;
                inverted.kind = Statement::Kind::Conditional; inverted.offset = offset;
                inverted.condition = make_expression(Expression::Kind::LogicalNot, offset);
                inverted.condition->left = std::move(predicate);
                inverted.then_statements = std::move(failure);
                value.statements.push_back(std::move(inverted));
                continue;
            }
            const bool explicit_do_if = token_.text == "do" &&
                (peek_next().text == "if" || peek_next().text == "ifnot" || peek_next().text == "unless");
            if (token_.text == "if" || token_.text == "ifnot" ||
                    token_.text == "unless" || explicit_do_if) {
                const auto offset = token_.offset;
                if (explicit_do_if) require("do");
                const bool negated = token_.text == "ifnot" || token_.text == "unless";
                advance();
                auto condition = expression();
                if (negated) {
                    auto inverted = make_expression(Expression::Kind::LogicalNot, offset);
                    inverted->left = std::move(condition);
                    condition = std::move(inverted);
                }
                if (terminal_try_finally && !native_pure_scalar_tree(*condition))
                    fail("native protected try guard requires a pure nonthrowing bool expression");
                const bool do_header = token_.text == "do" || (token_.text == ";" && peek_next().text == "do");
                const bool then_form = accept_keyword_if_header();
                if (explicit_do_if && (!then_form || do_header))
                    fail("do if/ifnot/unless requires 'then' and a final 'fi'");
                if (!then_form) require("{");
                // In a void function `if c do return; fi` is an ordinary conditional
                // whose arm returns (as in Java); the generic branch below parses
                // `return;` like any other arm statement. Only value-returning
                // functions use the scalar guarded-return lowering.
                if (value.returns_void && (token_.text == "return" || token_.text == "^") && peek_next().text != ";")
                    fail("RETURN_VOID_VALUE: void function cannot return a value");
                if (!value.returns_void && accept_return_marker()) {
                    if (value.early_returns.size() == 8)
                        fail("native guarded return limit exceeded (8)");
                    GuardedReturn guard;
                    guard.offset = offset;
                    guard.condition = std::move(condition);
                    guard.result = expression();
                    if (terminal_try_finally && !nonthrowing_protected_read(*guard.result))
                        fail("native protected try return requires nonthrowing scalar/field read");
                    require(";");
                    if (!then_form) close_brace_arm();
                    // Forward-port #786: braced terminal else uses the same
                    // typed structured CFG. Keep legacy single return guards
                    // and protected/class return restrictions unchanged.
                    const bool full_conditional =
                        (then_form || token_.text == "else") &&
                        value.return_class.empty() && !terminal_try_finally;
                    if (!full_conditional && token_.text == "else")
                        fail("native guarded return cannot take an else branch in this context");
                    if (full_conditional) {
                        promote_scalar_return_guards();
                        if (++branch_count > 128) fail("native structured return branch limit exceeded (128)");
                        Statement conditional; conditional.kind = Statement::Kind::Conditional; conditional.offset = offset;
                        conditional.condition = std::move(guard.condition);
                        Statement terminal; terminal.kind = Statement::Kind::Return; terminal.offset = offset;
                        terminal.expression = std::move(guard.result); conditional.then_statements.push_back(std::move(terminal));
                        if (then_form) keyword_tail(conditional, do_header);
                        else if (accept("else")) {
                            require("{");
                            conditional.else_statements = branch_arm(false, false);
                            close_brace_arm();
                        }
                        close_conditional(then_form, active_keyword_if);
                        value.statements.push_back(std::move(conditional));
                    } else {
                        close_conditional(then_form, active_keyword_if);
                        value.early_returns.push_back(std::move(guard));
                        return_guards_started = true;
                    }
                } else {
                    if (terminal_try_finally)
                        fail("native terminal try supports only guarded return branches");
                    promote_scalar_return_guards();
                    // Match the existing finite structured-return/guard budget.
                    // The separate nested-arm depth and size limits remain unchanged.
                    if (++branch_count > 128)
                        fail("native conditional CFG limit exceeded (128)");
                    Statement conditional;
                    conditional.kind = Statement::Kind::Conditional;
                    conditional.offset = offset;
                    conditional.condition = std::move(condition);
                    conditional.then_statements = branch_arm(false, then_form);
                    if (!then_form) close_brace_arm();
                    if (then_form) keyword_tail(conditional, do_header);
                    else if (accept("else")) {
                        require("{");
                        conditional.else_statements = branch_arm(false, false);
                        close_brace_arm();
                    }
                    close_conditional(then_form, active_keyword_if);
                    value.statements.push_back(std::move(conditional));
                }
                continue;
            }
            if (return_guards_started)
                fail("native statements cannot follow guarded returns");
            if (token_.text == "using" && peek_next().kind == Kind::Identifier) {
                if (terminal_try_finally)
                    fail("native telemetry scope inside protected try requires unified unwind proof");
                value.statements.push_back(using_telemetry_span());
                continue;
            }
            if (token_.text == "log" && !module_names_.count("log")) {
                if (terminal_try_finally)
                    fail("native log.info inside protected try requires verified unwind gate");
                value.statements.push_back(telemetry_log_info());
                continue;
            }
            if (ready_future_local()) continue;
            // Late immutable ActorRef binding in the straight-line root actor
            // bootstrap. Keep it in lexical effect order instead of hoisting
            // construction above a preceding physical stop or DATA send.
            if ((token_.text == "const" || token_.text == "val") && [&] {
                    Lexer look = lexer_;
                    return look.next().kind == Kind::Identifier
                        && look.next().text == "=" && look.next().text == "spawn";
                }()) {
                if (!owner.empty() || value.name != "main" ||
                        !value.parameters.empty() || value.returns_void ||
                        value.actor_actions.empty() || !value.locals.empty() ||
                        !value.statements.empty() || !value.early_returns.empty() ||
                        !value.ready_await_actor.empty() || !value.done_await_actor.empty() ||
                        !value.ready_future_name.empty() || !value.source_tasks.empty() ||
                        !value.future_pipelines.empty() || terminal_try_finally)
                    fail("late actor spawn requires straight-line synchronous root actor bootstrap");
                ActorSpawnBinding spawned;
                spawned.offset = token_.offset;
                spawned.after_actor_effect = true;
                advance();
                spawned.name = identifier();
                require("="); require("spawn");
                spawned.actor_type = identifier();
                spawned.declared_type.kind = SourceType::Kind::ActorRef;
                spawned.declared_type.argument = spawned.actor_type;
                require("("); require(")"); require(";");
                value.actor_spawns.push_back(std::move(spawned));
                value.actor_actions.push_back({ActorAction::Kind::Spawn,
                                               value.actor_spawns.size() - 1});
                continue;
            }
            if (token_.text == "const" || token_.text == "val" || token_.text == "let" ||
                        token_.text == "int" || token_.text == "bool" ||
                        token_.text == "string" || token_.text == "String") {
                value.statements.push_back(scoped_local(true)); continue;
            }
            if (token_.text == "await") {
                const std::size_t await_offset = token_.offset;
                advance();
                if (!value.ready_await_actor.empty() || !value.done_await_actor.empty())
                    fail("native source supports only one direct ActorRef lifecycle await");
                const std::string awaited = identifier();
                if (!value.ready_future_name.empty()) {
                    if (awaited != value.ready_future_name || token_.text != ";")
                        fail("native Future<void> await requires its declared readiness token");
                    if (!value.actor_actions.empty() || !value.statements.empty())
                        fail("await get_ready must precede post-await actor effects");
                    value.ready_await_actor = value.ready_future_actor;
                    value.ready_await_offset = await_offset;
                    value.ready_await_form = NativeAwaitForm::FutureValue;
                    require(";");
                    continue;
                }
                // ActorRef<T> implements HasFuture: `await actor;` is
                // equivalent to `await actor.get_ready();`, never get_done().
                // get_done remains an explicit physical-quiescence await.
                if (accept(";")) {
                    if (!value.actor_actions.empty() || !value.statements.empty())
                        fail("await get_ready must precede post-await actor effects");
                    value.ready_await_actor = awaited;
                    value.ready_await_offset = await_offset;
                    value.ready_await_form = NativeAwaitForm::DirectHasFuture;
                    continue;
                }
                if (token_.text != ".")
                    fail("native await requires HasFuture ActorRef or explicit get_ready()/get_done()");
                require(".");
                const std::string lifecycle = identifier();
                require("(");
                require(")");
                require(";");
                if (lifecycle == "get_ready") {
                    if (!value.actor_actions.empty() || !value.statements.empty())
                        fail("await get_ready must precede post-await actor effects");
                    value.ready_await_actor = awaited;
                    value.ready_await_offset = await_offset;
                    value.ready_await_form = NativeAwaitForm::ExplicitGetReady;
                } else if (lifecycle == "get_done") {
                    value.done_await_actor = awaited;
                    value.done_await_offset = await_offset;
                } else {
                    fail("native async/channel/select boundary unsupported: only ActorRef.get_ready/get_done is lowered");
                }
                continue;
            }
            if (token_.text != "defer" && exceptional_control(token_.text))
                fail("native exception/control effect unsupported");
            if (accept("defer")) {
                Statement deferred;
                deferred.kind = Statement::Kind::Defer;
                deferred.offset = token_.offset;
                auto target = primary();
                if (token_.kind == Kind::Symbol && token_.text == "|>") {
                    // Bounded native factory profile: one explicit immutable
                    // int/bool capture, a chain of ordinary named scalar stages,
                    // and one direct cleanup(capture) body. Publish the
                    // generated local BEFORE its deferred call. The existing
                    // root-scope lifetime and cleanup CFG keep the slot alive
                    // through all supported returns. No closure object or
                    // dynamic invocation is emitted.
                    if (terminal_try_finally || value.caught_throw_value)
                        fail("native defer factory in protected scope requires checked unwind lowering");
                    std::size_t stages = 0;
                    bool final_factory = false;
                    while (accept("|>")) {
                        if (++stages > kMaxNativePipelineStages)
                            fail("native defer pipeline exceeds 128 stages");
                        if (token_.kind == Kind::Symbol && token_.text == "(" &&
                                peek_next().text == "|") {
                            require("("); require("|");
                            ScalarType capture_type;
                            if (accept("int")) capture_type = ScalarType::I64;
                            else if (accept("bool")) capture_type = ScalarType::Bool;
                            else fail("native defer factory requires an int or bool capture");
                            const std::string parameter = identifier();
                            require("|"); require("->");
                            if (!accept("_")) require("||");
                            require("->"); require("{");
                            const auto cleanup_offset = token_.offset;
                            const std::string callee = identifier();
                            if (callee == parameter)
                                fail("native defer factory cleanup must be a direct named function");
                            require("(");
                            if (identifier() != parameter)
                                fail("native defer factory may use only its explicit capture");
                            require(")"); require(";"); require("}"); require(")"); require(";");

                            Statement captured;
                            captured.kind = Statement::Kind::ScopedLocal;
                            captured.offset = deferred.offset;
                            captured.branch_local = std::make_unique<LocalBinding>();
                            auto& local = *captured.branch_local;
                            // A dollar sign is not a native source identifier character.
                            // Offset is unique for each registration in a function.
                            local.name = "$defer_capture_" + std::to_string(deferred.offset);
                            local.offset = deferred.offset;
                            local.scalar_type = capture_type;
                            local.initializer = std::move(target);
                            local.assignable = false;
                            local.owner_mutable = false;

                            auto call = make_expression(Expression::Kind::Call, cleanup_offset);
                            call->name = callee;
                            auto argument = make_expression(Expression::Kind::Variable, cleanup_offset);
                            argument->name = local.name;
                            call->arguments.push_back(std::move(argument));
                            call->argument_names.emplace_back("");
                            deferred.expression = std::move(call);
                            deferred.static_defer_factory = true;
                            value.statements.push_back(std::move(captured));
                            value.statements.push_back(std::move(deferred));
                            final_factory = true;
                            break;
                        }
                        auto stage = primary();
                        if (stage->kind != Expression::Kind::Variable &&
                                stage->kind != Expression::Kind::Call)
                            fail("native defer pipeline requires named scalar stages and an inline factory");
                        stage->kind = Expression::Kind::Call;
                        stage->pipeline_stage = true;
                        stage->arguments.insert(stage->arguments.begin(), std::move(target));
                        stage->argument_names.insert(stage->argument_names.begin(), "");
                        target = std::move(stage);
                    }
                    if (!final_factory)
                        fail("native defer pipeline requires a checked inline factory");
                    continue;
                }
                if (target->kind == Expression::Kind::Field && accept("=")) {
                    if (!target->left || target->left->kind != Expression::Kind::Variable)
                        fail("native deferred field assignment requires named class receiver");
                    deferred.receiver = target->left->name;
                    deferred.field = target->name;
                    deferred.expression = expression();
                } else if (target->kind == Expression::Kind::Call) {
                    deferred.expression = std::move(target);
                } else {
                    fail("native defer requires a direct function call or class field assignment");
                }
                require(";");
                value.statements.push_back(std::move(deferred));
                continue;
            }
            // stop! is a contiguous contextual alias of graceful stop,
            // not a force-stop, cancellation or a new actor capability.
            // Preserve exactly the existing ActorAction::Kind::Stop lowering.
            if (token_.text == "stop") {
                const std::size_t stop_offset = token_.offset;
                advance();
                if (token_.text == "!" && token_.offset == stop_offset + 4) {
                    advance();
                    if (token_.offset == stop_offset + 5 &&
                            (token_.kind == Kind::Identifier || token_.text == "!"))
                        fail("stop! requires an operand boundary; stop!name and stop!! are invalid");
                }
                if (!value.done_await_actor.empty())
                    fail("actor effects after await get_done are unsupported");
                value.actor_stops.push_back(identifier());
                require(";");
                value.actor_actions.push_back({ActorAction::Kind::Stop,
                                               value.actor_stops.size() - 1});
                continue;
            }
            if (token_.text == "rt") {
                const auto intrinsic_offset = token_.offset;
                advance();
                reject_unlowered_rt_fail();
                if (accept("array_commit_filled")) {
                    // Restricted, compiler-only transaction over four
                    // owned array fields in declaration order.
                    Statement effect;
                    effect.kind = Statement::Kind::ArrayCommitFilled;
                    effect.offset = intrinsic_offset;
                    require("(");
                    effect.receiver = identifier();
                    require(",");
                    effect.array_commit_length = expression();
                    for (std::size_t i = 0; i < 4; ++i) {
                        require(",");
                        effect.array_commit_values.push_back(expression());
                    }
                    require(")");
                    require(";");
                    value.statements.push_back(std::move(effect));
                    continue;
                }
                if (token_.text == "cooperate") {
                    throw std::runtime_error(
                            "native rt cooperate requires verified heap-owned continuation lowering"
                            " at byte " + std::to_string(token_.offset));
                }
                fail("native rt statement unsupported until suspension lowering");
            }
            Statement statement;
            statement.offset = token_.offset;
            // Java/canonical spelling `worker.stop();` is the same request as
            // the native `stop worker;` statement on a direct ActorRef. `stop` is
            // a keyword, so recognise it by lookahead before expression parsing.
            if (token_.kind == Kind::Identifier && !reserved(token_.text) && [&] {
                    Lexer look = lexer_;
                    return look.next().text == "." && look.next().text == "stop"
                        && look.next().text == "(";
                }()) {
                const std::string reference = identifier();
                require(".");
                require("stop");
                require("(");
                require(")");
                require(";");
                if (!value.done_await_actor.empty())
                    fail("actor effects after await get_done are unsupported");
                value.actor_stops.push_back(reference);
                value.actor_actions.push_back({ActorAction::Kind::Stop,
                                               value.actor_stops.size() - 1});
                continue;
            }
            // Contextual literal transfer is admitted only in the existing
            // top-level scalar statement path. Plain assignment is unchanged.
            if (at_literal_transfer_set()) {
                value.statements.push_back(literal_transfer_set());
                continue;
            }
            // Contextual `set name = expr` shares the existing scalar-write checks.
            // A callable named set(...) and legacy statement forms are unchanged.
            if (token_.text == "set" && peek_next().kind == Kind::Identifier) {
                advance();
                statement.kind = Statement::Kind::ScalarWrite;
                statement.receiver = identifier();
                require("=");
                statement.expression = expression();
                require(";");
                value.statements.push_back(std::move(statement));
                continue;
            }
            auto action = primary();
            if (action->kind == Expression::Kind::Field && action->name == "send"
                    && accept("(")) {
                if (!value.done_await_actor.empty())
                    fail("actor effects after await get_done are unsupported");
                // Nested class receivers cannot alias unrelated ActorRef names.
                if (!action->left || action->left->kind != Expression::Kind::Variable)
                    fail("native actor send requires direct named ActorRef receiver");
                ActorSend send;
                send.offset = statement.offset;
                send.reference = action->left->name;
                send.payload = expression();
                require(")");
                require(";");
                value.actor_sends.push_back(std::move(send));
                value.actor_actions.push_back({ActorAction::Kind::Send,
                                               value.actor_sends.size() - 1});
                continue;
            }
            // Restrict compound XOR to scalar local names. Existing ScalarWrite
            // type/mutability checks and BitXor lowering remain authoritative.
            Expression::Kind compound_kind = Expression::Kind::ShiftLeft;
            if (action->kind == Expression::Kind::Variable && token_.text == "^^=") {
                const auto offset = token_.offset;
                advance();
                statement.kind = Statement::Kind::ScalarWrite;
                statement.receiver = action->name;
                auto rhs = make_expression(Expression::Kind::BitXor, offset);
                rhs->left = std::move(action);
                rhs->right = expression();
                statement.expression = std::move(rhs);
            } else if (action->kind == Expression::Kind::Variable && accept_compound_shift(compound_kind)) {
                // atto-spec bitwise-and-stream-operators-v1: `x <<<= n`, `x >>>= n`,
                // `x ashr= n` are `x = x op n` on a scalar local; the existing
                // ScalarWrite mutability/type checks and checked shift lowering apply.
                const auto offset = action->offset;
                statement.kind = Statement::Kind::ScalarWrite;
                statement.receiver = action->name;
                auto rhs = make_expression(compound_kind, offset);
                rhs->left = std::move(action);
                rhs->right = expression();
                statement.expression = std::move(rhs);
            } else if (action->kind == Expression::Kind::Variable && accept("=")) {
                statement.kind = Statement::Kind::ScalarWrite;
                statement.receiver = action->name; statement.expression = expression();
            } else if (action->kind == Expression::Kind::Field && accept("=")) {
                // No nested assignment may resolve through a flattened field.
                if (!action->left || action->left->kind != Expression::Kind::Variable)
                    fail("native field assignment requires direct named class receiver");
                statement.kind = Statement::Kind::FieldWrite;
                statement.receiver = action->left->name;
                statement.field = action->name;
                statement.expression = expression();
            } else if (action->kind == Expression::Kind::Call ||
                       action->kind == Expression::Kind::ArrayCall ||
                       action->kind == Expression::Kind::Console) {
                statement.kind = Statement::Kind::Call;
                statement.expression = std::move(action);
            } else {
                fail("expected class field assignment or function call statement");
            }
            require(";");
            value.statements.push_back(std::move(statement));
        }
        require_return_marker();
        if (!value.returns_void) {
            value.result = return_expression();
            if (value.scalar_while &&
                    (value.result->kind != Expression::Kind::Variable ||
                     value.result->name != value.scalar_while->counter))
                fail("experimental scalar loop must return the counter");
            if (value.bounded_actor_churn && !valid_bounded_actor_churn(value))
                fail("bounded actor churn requires the exact scoped actor and final counter");
            if (terminal_try_finally && !nonthrowing_protected_read(*value.result))
                fail("native protected try return requires nonthrowing scalar/field read");
        }
        if (!accept(";") && token_.text != "}") fail("expected ';' or closing return brace");
        if (terminal_try_finally) {
            require("}");
            // Java/Graal syntax requires catch. This native subset has no
            // throw-capable operations inside try; catch must be empty and
            // remains unreachable until typed exceptional CFG is implemented.
            require("catch");
            require("(");
            identifier();
            require(")");
            require("{");
            // Native try cannot throw: allow the Java-required catch return
            // only as a literal sentinel. It is unreachable by construction,
            // never lowered as a fake catch handler.
            if (accept_return_marker()) {
                if (value.returns_void)
                    fail("native nonthrowing catch return requires int result");
                if (token_.kind != Kind::Integer)
                    fail("native nonthrowing catch requires only an integer literal return");
                integer_literal();
                require(";");
            }
            if (token_.text != "}")
                fail("native nonthrowing catch requires only an optional integer literal return");
            require("}");
            require("finally");
            require("{");
            auto cleanup = branch_arm(true, false);
            require("}");
            // The protected region always exits via an evaluated scalar
            // return. Lower its finally effects as scope-exit actions
            // registered in reverse order: finally runs in source order,
            // before any previously registered outer-scope defers.
            for (auto it = cleanup.rbegin(); it != cleanup.rend(); ++it) {
                if (it->kind != Statement::Kind::Call &&
                        it->kind != Statement::Kind::FieldWrite)
                    fail("native finally permits only direct calls and class field writes");
                it->kind = Statement::Kind::Defer;
                value.statements.push_back(std::move(*it));
            }
        }
        require("}");
        return value;
    }

    // Eager scalar |> / <| pipelines are one-value callable application.
    // The reverse form is right-associative; neither is an actor/stream pipe.
    // Eager scalar |> and reverse <| lower to the SAME checked call AST.
    // Reverse stages are right-associative: f <| g <| x means f(g(x)).
    // Continuous actor pipe/rpipe remain distinct, fail-closed operations.
    // Recognize only an explicit tuple literal followed by a unary pattern.
    // The probe consumes no source and does not grant admission.
    bool unary_tuple_pattern_ahead() const {
        if (token_.kind != Kind::Symbol || token_.text != "(") return false;
        Lexer probe = lexer_;
        std::size_t depth = 1;
        bool comma = false;
        bool first = true;
        for (std::size_t count = 0; count < 2048; ++count) {
            const Token t = probe.next();
            if (t.kind == Kind::End) return false;
            if (t.kind == Kind::Symbol) {
                if (t.text == "(") ++depth;
                else if (t.text == ")") {
                    if (--depth == 0) {
                        if (!first && !comma) return false;
                        const Token pipe = probe.next();
                        if (pipe.kind != Kind::Symbol || pipe.text != "|>") return false;
                        const Token bar = probe.next();
                        return bar.kind == Kind::Symbol && bar.text == "|";
                    }
                } else if (t.text == "," && depth == 1) comma = true;
            }
            first = false;
        }
        return false;
    }

    // The helper body is a closed pure scalar expression. No captures,
    // arbitrary call targets, effects or hidden resource authority.
    bool tuple_pattern_scalar(const Expression& e,
            const std::unordered_set<std::string>* scope, std::size_t depth = 0) const {
        if (depth > 64) return false;
        using K = Expression::Kind;
        switch (e.kind) {
            case K::Integer: return true;
            case K::Variable:
                return !e.native_box_read && (!scope || scope->count(e.name) != 0);
            case K::Negate:
                return e.left && tuple_pattern_scalar(*e.left, scope, depth + 1);
            case K::Add: case K::Subtract: case K::Multiply:
                return e.left && e.right &&
                    tuple_pattern_scalar(*e.left, scope, depth + 1) &&
                    tuple_pattern_scalar(*e.right, scope, depth + 1);
            case K::Call:
                if (std::none_of(tuple_pattern_helpers_.begin(), tuple_pattern_helpers_.end(),
                    [&](const Function& f) { return f.name == e.name; })) return false;
                for (const auto& arg : e.arguments)
                    if (!arg || !tuple_pattern_scalar(*arg, scope, depth + 1)) return false;
                return true;
            default: return false;
        }
    }

    std::unique_ptr<Expression> leading_scalar_body(
            const std::unordered_set<std::string>& bindings,
            std::size_t& budget, unsigned depth = 0, unsigned precedence = 0) {
        using K = Expression::Kind;
        if (depth > 32 || budget == 0)
            fail("NATIVE_LEADING_LAMBDA_PROFILE: body limit");
        --budget;
        const auto offset = token_.offset;
        const auto sym = [&](std::string_view spelling) {
            return token_.kind == Kind::Symbol && token_.text == spelling;
        };
        std::unique_ptr<Expression> left;
        if (sym("-")) {
            advance();
            // The signed minimum is an atomic literal: its positive
            // magnitude is not a valid signed i64 operand.
            if (token_.kind == Kind::Integer) {
                std::string digits(token_.text);
                if (!digits.empty() && digits.front() != '_' &&
                    digits.back() != '_' && digits.find("__") == std::string::npos) {
                    digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
                    digits.erase(0, digits.find_first_not_of('0'));
                    if (digits == "9223372036854775808") {
                        left = make_expression(K::Integer, offset);
                        left->integer = std::numeric_limits<std::int64_t>::min();
                        advance();
                    }
                }
            }
            if (!left) {
                left = make_expression(K::Negate, offset);
                left->left = leading_scalar_body(bindings, budget, depth + 1, 3);
            }
        } else if (sym("(")) {
            advance();
            left = leading_scalar_body(bindings, budget, depth + 1);
            if (!sym(")")) fail("NATIVE_LEADING_LAMBDA_PROFILE: expected grouped operand close");
            advance();
        } else if (token_.kind == Kind::Integer) {
            left = make_expression(K::Integer, offset);
            left->integer = integer_literal();
        } else if (token_.kind == Kind::Identifier &&
                   bindings.count(std::string(token_.text))) {
            left = make_expression(K::Variable, offset);
            left->name = std::string(token_.text);
            advance();
        } else {
            fail("NATIVE_LEADING_LAMBDA_PROFILE: expected integer or bound parameter");
        }
        for (;;) {
            const unsigned binding = sym("*") ? 2u : (sym("+") || sym("-")) ? 1u : 0u;
            if (binding == 0 || binding < precedence) return left;
            if (budget == 0) fail("NATIVE_LEADING_LAMBDA_PROFILE: body limit");
            --budget;
            const auto kind = sym("*") ? K::Multiply : sym("+") ? K::Add : K::Subtract;
            const auto op_offset = token_.offset;
            advance();
            auto op = make_expression(kind, op_offset);
            op->left = std::move(left);
            op->right = leading_scalar_body(bindings, budget, depth + 1, binding + 1);
            left = std::move(op);
        }
    }

    // Token-only lookahead. Recognize a leading result declaration after
    // at most eight preceding plain const integer literal bindings.
    bool leading_scalar_binding_ahead() {
        if (token_.kind != Kind::Identifier || token_.text != "const") return false;
        Lexer look = lexer_;
        Token t = token_;
        for (unsigned n = 0; n <= 8; ++n) {
            if (t.kind != Kind::Identifier || t.text != "const") return false;
            t = look.next();
            if (t.kind != Kind::Identifier) return false;
            t = look.next();
            if (t.kind != Kind::Symbol || t.text != "=") return false;
            t = look.next();
            if (t.kind == Kind::Symbol && t.text == "<") return true;
            if (t.kind == Kind::Identifier)
                return look.next().text == "\xE2\x80\xA2";
            if (t.kind == Kind::Symbol && t.text == "-") t = look.next();
            if (t.kind != Kind::Integer || look.next().text != ";") return false;
            t = look.next();
        }
        return false;
    }

    QuantityUnit read_quantity_unit() {
        const std::string name = identifier();
        auto found = quantity_units_.find(name);
        if (found == quantity_units_.end()) fail("E_UNIT_NAME: unknown unit '" + name + "'");
        return found->second;
    }

    std::int64_t read_quantity_factor() {
        if (token_.kind != Kind::Integer)
            fail("E_UNIT_SCALE: expected a positive signed i64 factor");
        std::int64_t factor;
        try {
            factor = integer_literal();
        } catch (const std::runtime_error&) {
            fail("E_UNIT_SCALE: expected a positive signed i64 factor");
        }
        if (factor <= 0) fail("E_UNIT_SCALE: expected a positive signed i64 factor");
        return factor;
    }

    void quantity_declaration() {
        require("define");
        const bool dimension = accept("dimension");
        if (!dimension) require("unit");
        const auto name = identifier();
        if (quantity_dimensions_.size() + quantity_units_.size() >= 128)
            fail("E_UNIT_LIMIT: more than 128 quantity declarations");
        if (quantity_dimensions_.count(name) || quantity_units_.count(name))
            fail("E_UNIT_DUPLICATE: quantity name '" + name + "' is already declared");
        if (dimension) {
            require(";");
            quantity_dimensions_.emplace(name, QuantityUnit::base(name));
            return;
        }
        require(":");
        const auto dimension_name = identifier();
        const auto base = quantity_dimensions_.find(dimension_name);
        if (base == quantity_dimensions_.end()) fail("E_UNIT_NAME: unknown dimension '" + dimension_name + "'");
        auto unit = base->second;
        if (accept("=")) {
            if (token_.kind == Kind::Integer) {
                const auto factor = read_quantity_factor();
                require("*");
                unit = read_quantity_unit().scale(factor, false);
            } else {
                unit = read_quantity_unit();
                if (accept("/")) unit = unit.scale(read_quantity_factor(), true);
                else if (accept("*")) unit = unit.scale(read_quantity_factor(), false);
            }
            if (!unit.same_dimension(base->second)) fail("E_UNIT_DIMENSION: derived unit has the wrong dimension");
        } else if (!quantity_canonical_units_.insert(dimension_name).second) {
            fail("E_UNIT_DUPLICATE: dimension already has a canonical unit");
        }
        require(";");
        quantity_units_.emplace(name, std::move(unit));
    }

    bool has_quantity_return() const {
        if (quantity_dimensions_.empty()) return false;
        Lexer cursor = lexer_;
        for (Token token = token_; token.kind != Kind::End; token = cursor.next()) {
            if (token.text == ";" || token.text == "{" || token.text == "}" ||
                    token.text == "end" || token.text == "return") break;
            if (token.text == "." || token.text == "::") {
                Lexer suffix = cursor;
                if (suffix.next().text == "<" && suffix.next().kind == Kind::Identifier
                        && suffix.next().text == ">") return true;
            }
            if (token.text == "as") {
                Lexer suffix = cursor;
                if (quantity_units_.count(std::string(suffix.next().text))) return true;
            }
            if (token.kind != Kind::Integer) continue;
            Lexer suffix = cursor;
            const auto open = suffix.next();
            if (open.text == "<" && open.offset == token.offset + token.text.size() &&
                    suffix.next().kind == Kind::Identifier && suffix.next().text == ">") return true;
        }
        return false;
    }

    void parse_leading_scalar_binding(Function& value) {
        std::unordered_set<std::string> locals;
        std::string callable;
        for (;;) {
            require("const");
            const auto offset = token_.offset;
            auto name = identifier();
            if (name == "_" || name == "self" || name == "arguments" ||
                locals.count(name))
                fail("NATIVE_LEADING_LAMBDA_PROFILE: invalid or duplicate binding");
            require("=");
            if (token_.text == "<" || token_.kind == Kind::Identifier) {
                callable = std::move(name);
                if (accept("<")) { require("int"); require(">"); }
                else { require("int"); require("\xE2\x80\xA2"); }
                break;
            }
            if (locals.size() >= 8)
                fail("NATIVE_LEADING_LAMBDA_PROFILE: capture binding limit");
            LocalBinding local;
            local.offset = offset;
            local.name = name;
            local.scalar_type = ScalarType::I64;
            local.initializer = make_expression(Expression::Kind::Integer, token_.offset);
            local.initializer->integer = signed_integer_literal();
            require(";");
            locals.insert(name);
            value.locals.push_back(std::move(local));
        }
        Function helper;
        helper.offset = token_.offset;
        helper.native_internal = true;
        helper.return_type = ScalarType::I64;
        std::unordered_set<std::string> formals;
        if (!accept("||")) {
            require("|");
            do {
                if (helper.parameters.size() >= 8)
                    fail("NATIVE_LEADING_LAMBDA_PROFILE: arity limit");
                std::string name;
                if (accept("int")) name = identifier();
                else { name = identifier(); require(":"); require("int"); }
                if (name == "_" || name == "self" || name == "arguments" ||
                    !formals.insert(name).second)
                    fail("NATIVE_LEADING_LAMBDA_PROFILE: invalid or duplicate formal");
                Parameter param;
                param.name = std::move(name);
                param.scalar_type = ScalarType::I64;
                helper.parameters.push_back(std::move(param));
            } while (accept(","));
            require("|");
        }
        require("->");
        const bool block = accept("{");
        if (block) require("return");
        auto scope = formals;
        scope.insert(locals.begin(), locals.end());
        std::size_t body_budget = 64;
        helper.result = leading_scalar_body(scope, body_budget);
        if (block) { require(";"); require("}"); }
        require(";");
        require_return_marker();
        const auto explicit_arity = helper.parameters.size();
        std::unordered_set<std::string> captured;
        std::vector<std::string> capture_order;
        std::function<void(const Expression&)> collect = [&](const Expression& e) {
            if (e.kind == Expression::Kind::Variable &&
                !formals.count(e.name) && captured.insert(e.name).second)
                capture_order.push_back(e.name);
            if (e.left) collect(*e.left);
            if (e.right) collect(*e.right);
        };
        collect(*helper.result);
        if (explicit_arity + capture_order.size() > 8)
            fail("NATIVE_LEADING_LAMBDA_PROFILE: total scalar slots exceed eight");
        for (const auto& name : capture_order) {
            Parameter param;
            param.name = name;
            param.scalar_type = ScalarType::I64;
            helper.parameters.push_back(std::move(param));
        }
        helper.name = "$atto_leading_scalar$" + std::to_string(leading_scalar_helpers_.size());
        std::size_t budget = 128;
        unsigned calls = 0;
        std::function<std::unique_ptr<Expression>(unsigned, unsigned, bool)> terminal;
        terminal = [&](unsigned depth, unsigned precedence, bool argument) -> std::unique_ptr<Expression> {
            using K = Expression::Kind;
            if (depth > 16 || budget == 0)
                fail("NATIVE_LEADING_LAMBDA_PROFILE: terminal budget");
            --budget;
            const auto offset = token_.offset;
            std::unique_ptr<Expression> left;
            if (accept("(")) {
                left = terminal(depth + 1, 0, argument);
                require(")");
            } else if (argument && token_.kind == Kind::Symbol && token_.text == "-") {
                advance();
                if (token_.kind == Kind::Integer) {
                    std::string digits(token_.text);
                    if (!digits.empty() && digits.front() != '_' &&
                        digits.back() != '_' && digits.find("__") == std::string::npos) {
                        digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
                        digits.erase(0, digits.find_first_not_of('0'));
                        if (digits == "9223372036854775808") {
                            left = make_expression(K::Integer, offset);
                            left->integer = std::numeric_limits<std::int64_t>::min();
                            advance();
                        }
                    }
                }
                if (!left) {
                    left = make_expression(K::Negate, offset);
                    left->left = terminal(depth + 1, 3, true);
                }
            } else if (argument && token_.kind == Kind::Integer) {
                left = make_expression(K::Integer, offset);
                left->integer = integer_literal();
            } else {
                if (identifier() != callable || ++calls > 16)
                    fail("NATIVE_LEADING_LAMBDA_PROFILE: terminal call must target local callable");
                require("(");
                auto call = make_expression(K::Call, offset);
                call->name = helper.name;
                for (std::size_t i = 0; i < explicit_arity; ++i) {
                    if (i) require(",");
                    // All nested arguments share the caller's depth, node and call limits.
                    call->arguments.push_back(terminal(depth + 1, 0, true));
                }
                require(")");
                for (const auto& name : capture_order) {
                    auto read = make_expression(K::Variable, offset);
                    read->name = name;
                    call->arguments.push_back(std::move(read));
                }
                call->argument_names.resize(call->arguments.size());
                left = std::move(call);
            }
            for (;;) {
                const auto sym = [&](std::string_view spelling) {
                    return token_.kind == Kind::Symbol && token_.text == spelling;
                };
                const unsigned binding = sym("*") ? 2u : (sym("+") || sym("-")) ? 1u : 0u;
                if (binding == 0 || binding < precedence) return left;
                if (budget == 0) fail("NATIVE_LEADING_LAMBDA_PROFILE: terminal budget");
                --budget;
                const auto kind = sym("*") ? K::Multiply : sym("+") ? K::Add : K::Subtract;
                const auto op_offset = token_.offset;
                advance();
                auto op = make_expression(kind, op_offset);
                op->left = std::move(left);
                op->right = terminal(depth + 1, binding + 1, argument);
                left = std::move(op);
            }
        };
        value.result = terminal(0, 0, false);
        require(";");
        leading_scalar_helpers_.push_back(std::move(helper));
    }

    std::unique_ptr<Expression> unary_tuple_pattern() {
        if (++tuple_pattern_depth_ > 32)
            fail("NATIVE_TUPLE_PATTERN_DEPTH: nesting exceeds 32");
        struct DepthGuard {
            std::size_t& depth;
            ~DepthGuard() { --depth; }
        } guard{tuple_pattern_depth_};
        const auto offset = token_.offset;
        require("(");
        std::vector<std::unique_ptr<Expression>> values;
        if (!accept(")")) {
            for (;;) {
                if (values.size() >= 8) fail("NATIVE_TUPLE_PATTERN_ARITY: maximum 8");
                auto value = expression();
                if (!tuple_pattern_scalar(*value, nullptr))
                    fail("NATIVE_TUPLE_PATTERN_TYPE: root elements require pure scalar int");
                values.push_back(std::move(value));
                if (!accept(",")) { require(")"); break; }
                if (accept(")")) break;
            }
        }
        require("|>");
        require("|");
        require("(");
        Function helper;
        helper.offset = offset;
        helper.native_internal = true;
        helper.return_type = ScalarType::I64;
        std::unordered_set<std::string> bindings;
        if (!accept(")")) {
            for (;;) {
                if (helper.parameters.size() >= 8)
                    fail("NATIVE_TUPLE_PATTERN_ARITY: maximum 8");
                auto name = identifier();
                if (name == "arguments" || name == "self" ||
                    (name != "_" && !bindings.insert(name).second))
                    fail("NATIVE_TUPLE_PATTERN_DUPLICATE_BINDING");
                if (accept(":")) {
                    if (name == "_") fail("NATIVE_TUPLE_PATTERN_TYPED_DISCARD");
                    require("int");
                }
                Parameter param;
                param.name = name;
                param.scalar_type = ScalarType::I64;
                helper.parameters.push_back(std::move(param));
                if (!accept(",")) {
                    if (helper.parameters.size() == 1)
                        fail("NATIVE_TUPLE_PATTERN_SINGLETON: trailing comma required");
                    require(")");
                    break;
                }
                if (accept(")")) break;
            }
        }
        if (helper.parameters.size() != values.size())
            fail("NATIVE_TUPLE_PATTERN_ARITY: pattern and value differ");
        // The ownership CFG validates every parameter as a lexical place.
        // Generate valid, collision-free lexical identifiers for discards only
        // after all source binders are known. They never enter the body scope.
        for (std::size_t i = 0; i < helper.parameters.size(); ++i) {
            if (helper.parameters[i].name != "_") continue;
            auto name = "__atto_tuple_discard_" + std::to_string(i);
            while (bindings.count(name)) name += "_";
            helper.parameters[i].name = std::move(name);
        }
        require("|");
        require("->");
        helper.result = conditional();
        if (!tuple_pattern_scalar(*helper.result, &bindings))
            fail("NATIVE_TUPLE_PATTERN_BODY: only closed int arithmetic over bound leaves");
        if (tuple_pattern_helpers_.size() >= 128)
            fail("NATIVE_TUPLE_PATTERN_LIMIT: maximum 128 helpers");
        // '$' cannot be authored in identifiers. This private helper uses
        // the existing typed, checked, ordered scalar call ABI.
        helper.name = "$atto_tuple_pattern$" + std::to_string(tuple_pattern_helpers_.size());
        auto call = make_expression(Expression::Kind::Call, offset);
        call->name = helper.name;
        call->arguments = std::move(values);
        call->argument_names.resize(call->arguments.size());
        tuple_pattern_helpers_.push_back(std::move(helper));
        return call;
    }

    struct RefinedQuantity {
        QuantityUnit unit;
        VerifiedI64Range range;
        bool i32 = false;

        void require(const RefinedQuantity& actual, const char* category, const std::string& operation) const {
            if (unit.scalar() && !actual.unit.scalar())
                throw std::runtime_error("E_UNIT_ERASURE: " + operation + " requires dimensionless scale one");
            unit.require_compatible(actual.unit);
            if (!range.includes(actual.range))
                throw std::runtime_error(std::string(category) + ": cannot prove " + operation);
        }
    };

    struct VerifiedFunction {
        std::string lowered_name;
        std::vector<RefinedQuantity> parameters;
        RefinedQuantity result;
        std::vector<std::size_t> upper_parameters;
    };

    struct QuantityTerm {
        std::unique_ptr<Expression> expression;
        QuantityUnit unit;
        std::size_t depth = 0;
        VerifiedI64Range range;
        std::unordered_set<std::string> upper_bounds;
        bool i32 = false;

        RefinedQuantity type() const { return {unit, range, i32}; }
    };

    bool at_refined_quantity_alias() const {
        if (token_.text != "type") return false;
        Lexer next = lexer_;
        if (next.next().kind != Kind::Identifier || next.next().text != "=") return false;
        const auto carrier = next.next().text;
        return (carrier == "int" || carrier == "i32") && next.next().text == "where";
    }

    std::string read_quantity_comparison() {
        const auto op = token_.text;
        if (op != "<" && op != ">" && op != "<=" && op != ">=" && op != "eq")
            fail("E_REFINEMENT_PREDICATE: expected a signed interval comparison");
        advance();
        return std::string(op);
    }

    RefinedQuantity read_refined_type() {
        if (accept("int")) return {};
        if (accept("i32")) {
            if (strict_i64_) fail("E_VERIFY_UNSUPPORTED: i32 strict proof pending");
            return {QuantityUnit(), VerifiedI64Range::signed_i32(), true};
        }
        const auto name = identifier();
        auto found = refinement_aliases_.find(name);
        if (found == refinement_aliases_.end())
            fail("E_REFINEMENT_NAME: unknown verified scalar type '" + name + "'");
        return found->second;
    }

    void parse_refined_quantity_alias() {
        require("type");
        const auto name = identifier();
        require("=");
        const bool i32 = accept("i32");
        if (strict_i64_ && i32) fail("E_VERIFY_UNSUPPORTED: i32 strict proof pending");
        if (!i32) require("int");
        require("where");
        RefinedQuantity type{QuantityUnit(), i32 ? VerifiedI64Range::signed_i32() : VerifiedI64Range(), i32};
        bool has_unit = false;
        do {
            if (accept("units")) {
                if (has_unit) fail("E_UNIT_DUPLICATE: repeated unit clause");
                require("in");
                type.unit = read_quantity_unit();
                has_unit = true;
            } else {
                require("self");
                const auto op = read_quantity_comparison();
                type.range = type.range.constrain(op, signed_integer_literal());
            }
        } while (accept("and"));
        require(";");
        if (refinement_aliases_.size() >= 128) fail("E_REFINEMENT_LIMIT: too many aliases");
        if (name == "int" || name == "i32" || !refinement_aliases_.emplace(name, std::move(type)).second)
            fail("E_REFINEMENT_DUPLICATE: duplicate refinement name");
    }

    RefinedQuantity read_verified_bound(RefinedQuantity type, std::string_view op) {
        const auto number = token_.text == "-" ? peek_next() : token_;
        const auto value = signed_integer_literal();
        QuantityUnit unit;
        if (token_.text == "<" && token_.offset == number.offset + number.text.size()) {
            advance();
            unit = read_quantity_unit();
            require(">");
        }
        type.unit.require_compatible(unit);
        type.range = type.range.constrain(op, value);
        return type;
    }

    bool at_protocol_declaration() const {
        return token_.text == "define" && peek_next().text == "protocol";
    }

    void require_protocol(std::string_view text, std::string_view category = "E_PROTOCOL_SYNTAX") {
        if (!accept(text))
            fail(std::string(category) + ": expected '" + std::string(text) + "'");
    }

    std::string protocol_name() {
        if (token_.kind != Kind::Identifier || (reserved(token_.text) && token_.text != "pattern") ||
                token_.text == "i32")
            fail("E_PROTOCOL_SYNTAX: expected a protocol identifier");
        return identifier();
    }

    std::vector<ProtocolField> parse_protocol_payload() {
        std::vector<ProtocolField> payload;
        if (!accept("(")) return payload;
        std::unordered_set<std::string> names;
        if (!accept(")")) {
            do {
                if (payload.size() >= 16) fail("E_PROTOCOL_LIMIT: too many payload fields");
                if (token_.text != "int" && token_.text != "i32" &&
                        !refinement_aliases_.count(std::string(token_.text)))
                    fail("E_PROTOCOL_PAYLOAD: unknown scalar payload type");
                auto type = read_refined_type();
                auto field = protocol_name();
                if (!names.insert(field).second) fail("E_PROTOCOL_PAYLOAD: duplicate payload field name");
                payload.push_back({std::move(field), {
                    type.i32, type.range.minimum(), type.range.maximum(), std::move(type.unit)
                }});
            } while (accept(","));
            if (!accept(")")) fail("E_PROTOCOL_PAYLOAD: expected ')' after protocol payload");
        }
        return payload;
    }

    std::shared_ptr<const VerifiedProtocol> parse_protocol_declaration(
            std::unordered_set<std::string>& protocol_names) {
        require_protocol("define");
        require_protocol("protocol");
        auto protocol = std::make_shared<VerifiedProtocol>();
        if (token_.text == "int" || token_.text == "i32")
            fail("E_PROTOCOL_DUPLICATE: reserved protocol name");
        protocol->name = protocol_name();
        if (protocol_names.size() >= 64) fail("E_PROTOCOL_LIMIT: too many protocols");
        if (refinement_aliases_.count(protocol->name) || !protocol_names.insert(protocol->name).second)
            fail("E_PROTOCOL_DUPLICATE: duplicate protocol name");
        require_protocol("as");
        std::unordered_set<std::string> states;
        std::unordered_map<std::string, std::unordered_set<std::string>> outgoing;
        std::unordered_map<std::string, std::vector<ProtocolScalar>> signatures;
        while (!accept("end")) {
            if (token_.kind == Kind::End) fail("E_PROTOCOL_SYNTAX: expected a protocol clause or 'end'");
            auto first = protocol_name();
            if (token_.text != "->" && first == "initial") {
                if (!protocol->initial_state.empty()) fail("E_PROTOCOL_INITIAL: duplicate initial state");
                protocol->initial_state = protocol_name();
                states.insert(protocol->initial_state);
            } else if (token_.text != "->" && first == "terminal") {
                if (!protocol->terminal_states.insert(protocol_name()).second)
                    fail("E_PROTOCOL_TERMINAL: duplicate terminal state");
                if (protocol->terminal_states.size() > 128) fail("E_PROTOCOL_LIMIT: too many terminal states");
            } else {
                if (protocol->edges.size() >= 256) fail("E_PROTOCOL_LIMIT: too many protocol edges");
                require_protocol("->");
                auto target = protocol_name();
                require_protocol("on");
                auto message = protocol_name();
                states.insert(first);
                states.insert(target);
                if (!outgoing[first].insert(message).second)
                    fail("E_PROTOCOL_DUPLICATE: duplicate source state and message edge");
                auto payload = parse_protocol_payload();
                std::vector<ProtocolScalar> signature;
                for (const auto& field : payload) signature.push_back(field.type);
                const auto [entry, inserted] = signatures.try_emplace(message, std::move(signature));
                if (!inserted && entry->second != signature)
                    fail("E_PROTOCOL_PAYLOAD: inconsistent message payload type");
                protocol->edges.push_back({std::move(first), std::move(target), std::move(message), std::move(payload)});
            }
            if (states.size() > 128) fail("E_PROTOCOL_LIMIT: too many protocol states");
            require_protocol(";");
        }
        if (protocol->initial_state.empty()) fail("E_PROTOCOL_INITIAL: missing initial state");
        for (const auto& terminal : protocol->terminal_states) {
            if (!states.count(terminal)) fail("E_PROTOCOL_TERMINAL: unknown terminal state");
            if (outgoing.count(terminal)) fail("E_PROTOCOL_TERMINAL: terminal state has outgoing edges");
        }
        return protocol;
    }

    bool at_protocol_actor() const {
        if (token_.text != "define") return false;
        Lexer next = lexer_;
        return next.next().text == "actor" && next.next().kind == Kind::Identifier &&
            next.next().text == "implements";
    }

    std::shared_ptr<const VerifiedProtocolActor> parse_protocol_actor(
            const std::vector<std::shared_ptr<const VerifiedProtocol>>& protocols,
            std::unordered_set<std::string>& actor_names) {
        require_protocol("define");
        require_protocol("actor");
        auto actor = std::make_shared<VerifiedProtocolActor>();
        actor->name = protocol_name();
        if (actor_names.size() >= 64) fail("E_PROTOCOL_LIMIT: too many protocol actors");
        if (refinement_aliases_.count(actor->name) || !actor_names.insert(actor->name).second ||
                std::any_of(protocols.begin(), protocols.end(), [&](const auto& protocol) {
                    return protocol->name == actor->name;
                })) fail("E_PROTOCOL_ACTOR: duplicate actor name");
        require_protocol("implements");
        const auto target = protocol_name();
        const auto protocol = std::find_if(protocols.begin(), protocols.end(),
            [&](const auto& candidate) { return candidate->name == target; });
        if (protocol == protocols.end()) fail("E_PROTOCOL_ACTOR: unknown local protocol");
        actor->protocol = *protocol;
        require_protocol("as", "E_PROTOCOL_ACTOR");
        if (token_.text == "state" && peek_next().text == "{") {
            advance();
            require_protocol("{", "E_PROTOCOL_STATE");
            const auto type = read_refined_type();
            auto field = protocol_name();
            require_protocol("=", "E_PROTOCOL_STATE");
            const auto number = token_.text == "-" ? peek_next() : token_;
            const auto literal = signed_integer_literal();
            auto initial = quantity_literal(number, literal);
            type.require(initial.type(), "E_PROTOCOL_INVARIANT", "the initial actor field value");
            actor->field = ProtocolStateField{{std::move(field), {type.i32,
                type.range.minimum(), type.range.maximum(), type.unit}}, initial.range.minimum()};
            require_protocol(";", "E_PROTOCOL_STATE");
            require_protocol("}", "E_PROTOCOL_STATE");
        }

        std::unordered_map<std::string, const ProtocolEdge*> messages;
        std::unordered_set<std::string> state_dependent_destinations;
        for (const auto& edge : actor->protocol->edges) {
            const auto [entry, inserted] = messages.emplace(edge.message, &edge);
            if (!inserted && entry->second->target != edge.target)
                state_dependent_destinations.insert(edge.message);
        }
        std::unordered_set<std::string> seen;
        while (!accept("end")) {
            if (token_.kind == Kind::End) fail("E_PROTOCOL_HANDLER: expected a protocol handler or 'end'");
            auto message = protocol_name();
            const auto edge = messages.find(message);
            if (edge == messages.end()) fail("E_PROTOCOL_HANDLER: actor handles an undeclared message");
            if (!seen.insert(message).second) fail("E_PROTOCOL_HANDLER: duplicate protocol handler");
            if (token_.text != "(") fail("E_PROTOCOL_HANDLER: expected a parameter list");
            auto parameters = parse_protocol_payload();
            const auto& payload = edge->second->payload;
            if (!std::equal(parameters.begin(), parameters.end(), payload.begin(), payload.end(),
                    [](const auto& lhs, const auto& rhs) { return lhs.type == rhs.type; }))
                fail("E_PROTOCOL_PAYLOAD: handler parameter types differ from the message");
            require_protocol("->", "E_PROTOCOL_HANDLER");
            require_protocol("void", "E_PROTOCOL_HANDLER");
            require_protocol("{", "E_PROTOCOL_HANDLER");
            std::optional<std::uint16_t> increment_parameter;
            if (actor->field) {
                const auto& field = actor->field->field;
                if (std::any_of(parameters.begin(), parameters.end(),
                        [&](const auto& parameter) { return parameter.name == field.name; }))
                    fail("E_PROTOCOL_STATE: handler parameter shadows the actor field");
                if (accept(field.name)) {
                    require_protocol("=", "E_PROTOCOL_STATE");
                    require_protocol(field.name, "E_PROTOCOL_STATE");
                    require_protocol("+", "E_PROTOCOL_STATE");
                    const auto operand = protocol_name();
                    const auto parameter = std::find_if(parameters.begin(), parameters.end(),
                        [&](const auto& candidate) { return candidate.name == operand; });
                    if (parameter == parameters.end())
                        fail("E_PROTOCOL_STATE: increment must name a handler parameter");
                    if (parameter->type.i32 != field.type.i32)
                        fail("E_PROTOCOL_STATE: increment carrier differs from the actor field");
                    field.type.unit.require_compatible(parameter->type.unit);
                    increment_parameter = static_cast<std::uint16_t>(parameter - parameters.begin());
                    require_protocol(";", "E_PROTOCOL_STATE");
                }
            }
            require_protocol("transition", "E_PROTOCOL_TRANSITION");
            auto destination = protocol_name();
            if (state_dependent_destinations.count(message) || edge->second->target != destination)
                fail("E_PROTOCOL_TRANSITION: handler destination must match every edge for its message");
            require_protocol(";", "E_PROTOCOL_TRANSITION");
            require_protocol("}", "E_PROTOCOL_TRANSITION");
            actor->handlers.push_back({std::move(message), std::move(parameters), std::move(destination),
                increment_parameter});
        }
        if (seen.size() != messages.size()) fail("E_PROTOCOL_HANDLER: missing protocol handler");
        return actor;
    }

    void parse_protocol_guest(Program& program) {
        require_protocol("val", "E_PROTOCOL_GUEST");
        const auto local = identifier();
        require_protocol("=", "E_PROTOCOL_GUEST");
        require_protocol("spawn", "E_PROTOCOL_GUEST");
        auto guest = std::make_shared<VerifiedProtocolGuest>();
        guest->actor = protocol_name();
        const auto actor = std::find_if(program.protocol_actors.begin(), program.protocol_actors.end(),
            [&](const auto& candidate) { return candidate->name == guest->actor; });
        if (actor == program.protocol_actors.end()) fail("E_PROTOCOL_GUEST: unknown actor type");
        require_protocol("(", "E_PROTOCOL_GUEST");
        require_protocol(")", "E_PROTOCOL_GUEST");
        require_protocol(";", "E_PROTOCOL_GUEST");

        std::unordered_map<std::string, std::size_t> receipts;
        while (true) {
            require_protocol(local, "E_PROTOCOL_GUEST");
            require_protocol(".", "E_PROTOCOL_GUEST");
            if (accept("stop")) {
                require_protocol("(", "E_PROTOCOL_GUEST");
                require_protocol(")", "E_PROTOCOL_GUEST");
                require_protocol(";", "E_PROTOCOL_GUEST");
                break;
            }
            if (guest->turns.size() >= 64) fail("E_PROTOCOL_LIMIT: too many guest protocol turns");
            require_protocol("send", "E_PROTOCOL_GUEST");
            require_protocol("(", "E_PROTOCOL_GUEST");
            ProtocolGuestTurn turn;
            turn.message = protocol_name();
            const auto& handlers = (*actor)->handlers;
            const auto handler = std::find_if(handlers.begin(), handlers.end(),
                [&](const auto& candidate) { return candidate.message == turn.message; });
            if (handler == handlers.end()) fail("E_PROTOCOL_GUEST: unknown message tag");
            require_protocol("(", "E_PROTOCOL_GUEST");
            for (const auto& parameter : handler->parameters) {
                if (!turn.payload.empty()) require_protocol(",", "E_PROTOCOL_PAYLOAD");
                const auto number = token_.text == "-" ? peek_next() : token_;
                const auto literal = signed_integer_literal();
                const auto actual = quantity_literal(number, literal);
                const auto& type = parameter.type;
                RefinedQuantity expected{type.unit, VerifiedI64Range(type.minimum, type.maximum), type.i32};
                expected.require(actual.type(), "E_PROTOCOL_PAYLOAD", "the typed send argument");
                turn.payload.push_back(actual.range.minimum());
            }
            require_protocol(")", "E_PROTOCOL_PAYLOAD");
            require_protocol(")", "E_PROTOCOL_GUEST");
            require_protocol(";", "E_PROTOCOL_GUEST");
            require_protocol("val", "E_PROTOCOL_GUEST");
            const auto receipt = identifier();
            if (receipt == local || !receipts.emplace(receipt, guest->turns.size()).second)
                fail("E_PROTOCOL_GUEST: duplicate local binding");
            require_protocol("=", "E_PROTOCOL_GUEST");
            require_protocol(local, "E_PROTOCOL_GUEST");
            require_protocol(".", "E_PROTOCOL_GUEST");
            require_protocol("get_receipt", "E_PROTOCOL_GUEST");
            require_protocol("(", "E_PROTOCOL_GUEST");
            require_protocol(")", "E_PROTOCOL_GUEST");
            require_protocol(";", "E_PROTOCOL_GUEST");
            guest->turns.push_back(std::move(turn));
        }
        require_protocol("return", "E_PROTOCOL_GUEST");
        const auto selected = receipts.find(identifier());
        if (selected == receipts.end()) fail("E_PROTOCOL_GUEST: return requires a known receipt status");
        require_protocol(";", "E_PROTOCOL_GUEST");
        require_protocol("}", "E_PROTOCOL_GUEST");
        if (token_.kind != Kind::End) fail("E_PROTOCOL_GUEST: main must be the last declaration");
        guest->result = selected->second;
        program.protocol_guest = std::move(guest);
    }

    void parse_verified_functions(Program& program, bool protocol_actor_library) {
        while (at_refined_quantity_alias()) parse_refined_quantity_alias();
        if (strict_i64_ && (at_protocol_declaration() || at_protocol_actor()))
            fail("E_VERIFY_UNSUPPORTED: strict protocol effects not established");
        std::unordered_set<std::string> protocol_names;
        while (at_protocol_declaration()) program.protocols.push_back(parse_protocol_declaration(protocol_names));
        std::unordered_set<std::string> actor_names;
        while (at_protocol_actor())
            program.protocol_actors.push_back(parse_protocol_actor(program.protocols, actor_names));
        verified_callable_ = true;
        bool main_seen = false;
        while (token_.kind != Kind::End) {
            if (program.functions.size() >= 64) fail("E_REFINEMENT_LIMIT: too many verified functions");
            if (main_seen) fail("E_REFINEMENT_SCOPE: main must be the final verified function");
            const bool exported = accept("pub");
            if (!exported) accept("private");
            require("fnc");
            Function function;
            function.offset = token_.offset;
            const auto name = identifier();
            const bool main = name == "main";
            if (exported != main) fail("E_REFINEMENT_EXPORT: only the scalar main may be public");
            if (verified_functions_.count(name)) fail("E_REFINEMENT_DUPLICATE: duplicate verified function");
            function.name = main ? name : "$verified$" + name;
            function.exported = exported;
            function.native_internal = !exported;
            verified_locals_.clear();
            verified_upper_bounds_.clear();
            strict_slots_.clear();strict_arrays_.clear();
            require("(");
            if (token_.text != ")") {
                do {
                    if (function.parameters.size() >= 16) fail("E_REFINEMENT_LIMIT: too many parameters");
                    auto type = read_refined_type();
                    Parameter parameter;
                    parameter.name = identifier();
                    if (!verified_locals_.emplace(parameter.name, std::move(type)).second)
                        fail("E_REFINEMENT_DUPLICATE: duplicate parameter");
                    verified_upper_bounds_.emplace(parameter.name, std::unordered_set<std::string>{parameter.name});
                    function.parameters.push_back(std::move(parameter));
                } while (accept(","));
            }
            require(")");
            require("->");
            const auto declared_result = read_refined_type();
            auto guaranteed_result = declared_result;
            if (main && (!function.parameters.empty() || !declared_result.unit.scalar()
                    || !declared_result.range.includes(VerifiedI64Range())))
                fail("E_REFINEMENT_EXPORT: main must have signature () -> int");
            while (accept("requires")) {
                if (main) fail("E_REFINEMENT_EXPORT: main cannot require caller facts");
                const auto parameter = identifier();
                auto actual = verified_locals_.find(parameter);
                if (actual == verified_locals_.end()) fail("E_REFINEMENT_NAME: requires must name a parameter");
                actual->second = read_verified_bound(actual->second, read_quantity_comparison());
            }
            VerifiedFunction signature;
            signature.lowered_name = function.name;
            for (const auto& parameter : function.parameters)
                signature.parameters.push_back(verified_locals_.at(parameter.name));
            while (accept("ensures")) {
                require("result");
                const auto op = read_quantity_comparison();
                if (op == "<=" && token_.kind == Kind::Identifier) {
                    const auto name = identifier();
                    auto parameter = std::find_if(function.parameters.begin(), function.parameters.end(),
                        [&](const Parameter& param) { return param.name == name; });
                    if (parameter == function.parameters.end())
                        fail("E_REFINEMENT_NAME: ensures must name a parameter");
                    const auto index = static_cast<std::size_t>(parameter - function.parameters.begin());
                    guaranteed_result.unit.require_compatible(signature.parameters[index].unit);
                    signature.upper_parameters.push_back(index);
                } else {
                    guaranteed_result = read_verified_bound(std::move(guaranteed_result), op);
                }
            }
            signature.result = guaranteed_result;
            require("{");
            if (main && !program.protocol_actors.empty() && token_.text == "val") {
                auto lookahead = lexer_;
                if (lookahead.next().kind == Kind::Identifier && lookahead.next().text == "=" &&
                    lookahead.next().text == "spawn") {
                    if (protocol_actor_library || !program.functions.empty() ||
                        guaranteed_result.range.minimum() != declared_result.range.minimum() ||
                        guaranteed_result.range.maximum() != declared_result.range.maximum() ||
                        !signature.upper_parameters.empty())
                        fail("E_PROTOCOL_GUEST: actor main requires a standalone uncontracted entrypoint");
                    parse_protocol_guest(program);
                    return;
                }
            }
            while (!strict_i64_ && accept("val")) {
                if (function.locals.size() >= 128) fail("E_REFINEMENT_LIMIT: too many immutable bindings");
                LocalBinding local;
                local.offset = token_.offset;
                RefinedQuantity type;
                if (peek_next().text == ":") {
                    local.name = identifier();
                    require(":");
                    type = read_refined_type();
                } else {
                    type = read_refined_type();
                    local.name = identifier();
                }
                require("=");
                auto value = verified_expression(0);
                type.require(value.type(), "E_REFINEMENT_BINDING", "binding " + local.name);
                require(";");
                if (!verified_locals_.emplace(local.name, RefinedQuantity{type.unit, value.range, type.i32}).second)
                    fail("E_REFINEMENT_DUPLICATE: duplicate verified binding");
                verified_upper_bounds_.emplace(local.name, std::move(value.upper_bounds));
                local.initializer = std::move(value.expression);
                function.locals.push_back(std::move(local));
            }
            if(strict_i64_) {
                constexpr std::string_view prefix="__atto_strict_version_";
                for(const auto& [binding,fact]:verified_locals_){
                    (void)fact;
                    if(binding.compare(0,prefix.size(),prefix)==0)fail("E_VERIFY_UNSUPPORTED: reserved strict version identifier");
                }
                if(!strict_statement_block(declared_result,guaranteed_result,signature,function,name,
                        function.statements,{},0,true))
                    fail("E_VERIFY_UNSUPPORTED: strict function must return on all paths");
                require("}");
            } else {
                if (!accept("return"))
                    fail("E_REFINEMENT_BODY: expected an explicit return after immutable bindings");
                auto result = verified_expression(0);
                declared_result.require(result.type(), "E_REFINEMENT_RETURN", "return from " + name);
                guaranteed_result.require(result.type(), "E_REFINEMENT_POSTCONDITION", "ensures of " + name);
                for (const auto index : signature.upper_parameters) {
                    const auto& parameter = function.parameters[index].name;
                    if (!result.upper_bounds.count(parameter) && !result.range.at_most(signature.parameters[index].range))
                        fail("E_REFINEMENT_POSTCONDITION: cannot prove result <= " + parameter);
                }
                require(";");
                require("}");
                function.result = std::move(result.expression);
            }
            program.functions.push_back(std::move(function));
            verified_functions_.emplace(name, std::move(signature));
            main_seen = main;
        }
        if (protocol_actor_library) {
            if (program.protocol_actors.empty())
                fail("E_PROTOCOL_ACTOR: host protocol artifact requires a verified protocol actor");
            if (!program.functions.empty() && !main_seen)
                fail("E_REFINEMENT_EXPORT: verified functions require a public main");
        } else if (!main_seen) {
            fail("E_REFINEMENT_EXPORT: verified source requires a public main");
        }
    }

    using StrictFacts=std::unordered_map<std::string,RefinedQuantity>;
    struct StrictEdges {
        std::unique_ptr<Expression> test;
        StrictFacts yes,no;
    };
    static StrictFacts join_strict_facts(StrictFacts a,const StrictFacts& b) {
        for(auto& [name,value]:a)value.range=value.range.join(b.at(name).range);
        return a;
    }
    StrictEdges strict_condition(const StrictFacts& facts,std::size_t depth) {
        if(depth>16)fail("E_VERIFY_UNSUPPORTED: condition depth");
        auto p=strict_and(facts,depth);
        while(token_.text=="||") {
            auto at=token_.offset;advance();
            auto q=strict_and(p.no,depth);
            auto e=make_expression(Expression::Kind::LogicalOr,at);
            e->left=std::move(p.test);e->right=std::move(q.test);
            p={std::move(e),join_strict_facts(std::move(p.yes),q.yes),std::move(q.no)};
        }
        return p;
    }
    StrictEdges strict_and(const StrictFacts& facts,std::size_t depth) {
        auto p=strict_predicate(facts,depth);
        while(token_.text=="&&") {
            auto at=token_.offset;advance();
            auto q=strict_predicate(p.yes,depth);
            auto e=make_expression(Expression::Kind::LogicalAnd,at);
            e->left=std::move(p.test);e->right=std::move(q.test);
            p={std::move(e),std::move(q.yes),join_strict_facts(std::move(p.no),q.no)};
        }
        return p;
    }
    StrictEdges strict_predicate(const StrictFacts& facts,std::size_t depth) {
        if(depth>16)fail("E_VERIFY_UNSUPPORTED: predicate depth");
        verified_locals_=facts;
        auto at=token_.offset;
        if(accept("!")) {
            auto p=strict_predicate(facts,depth+1);
            auto e=make_expression(Expression::Kind::LogicalNot,at);e->left=std::move(p.test);
            return {std::move(e),std::move(p.no),std::move(p.yes)};
        }
        if(accept("(")) {
            auto p=strict_condition(facts,depth+1);require(")");return p;
        }
        auto l=verified_expression(0);
        std::string op(token_.text);advance();
        if(op=="eq")op="==";
        if(op=="neq"||op=="!eq")op="!=";
        auto kind=Expression::Kind::Equal;
        std::string_view inverse;
        if(op=="==")inverse="!=";
        else if(op=="!="){kind=Expression::Kind::NotEqual;inverse="==";}
        else if(op=="<"){kind=Expression::Kind::Less;inverse=">=";}
        else if(op=="<="){kind=Expression::Kind::LessEqual;inverse=">";}
        else if(op==">"){kind=Expression::Kind::Greater;inverse="<=";}
        else if(op==">="){kind=Expression::Kind::GreaterEqual;inverse="<";}
        else fail("E_VERIFY_UNSUPPORTED: strict comparison required");
        auto r=verified_expression(0);l.unit.require_compatible(r.unit);
        auto yes=facts,no=facts;
        auto swap_op=[](std::string_view test)->std::string_view{
            if(test=="<")return ">";
            if(test=="<=")return ">=";
            if(test==">")return "<";
            if(test==">=")return "<=";
            return test;
        };
        auto project=[&](const auto& operand,const auto& peer,std::string_view cmp,std::string_view neg){
            if(operand.expression->kind!=Expression::Kind::Variable)return;
            auto key=operand.expression->name;
            for(const auto& [source,slot]:strict_slots_)if(slot==key){key=source;break;}
            if(!facts.count(key))return;
            const auto original=facts.at(key).range;
            auto edge=[&](std::string_view test){
                if(test=="==")return original.restrict(">=",peer.minimum()).restrict("<=",peer.maximum());
                if(test=="!="&&peer.minimum()!=peer.maximum())return original;
                return original.restrict(test,(test=="<"||test=="<=")?peer.maximum():peer.minimum());
            };
            yes.at(key).range=edge(cmp);
            no.at(key).range=edge(neg);
        };
        project(l,r.range,op,inverse);
        project(r,l.range,swap_op(op),swap_op(inverse));
        auto e=make_expression(kind,at);e->left=std::move(l.expression);e->right=std::move(r.expression);
        return {std::move(e),std::move(yes),std::move(no)};
    }
    struct StrictLoopExitContext {
        std::unordered_map<std::string,RefinedQuantity> writes;
        bool has_break=false;
    };
    bool strict_statement_block(const RefinedQuantity& declared,const RefinedQuantity& guaranteed,
            const VerifiedFunction& signature,Function& function,const std::string& name,
            std::vector<Statement>& body,std::unordered_map<std::string,RefinedQuantity> mutable_types,
            std::size_t depth,bool root=false,StrictLoopExitContext* active_loop=nullptr) {
        if(depth>16)fail("E_VERIFY_UNSUPPORTED: strict block depth");
        constexpr std::string_view prefix="__atto_strict_version_";
        bool returned=false;
        while(token_.text!="}"){
            if(returned)fail("E_VERIFY_UNSUPPORTED: statement after strict return");
            if(body.size()>=128)fail("E_REFINEMENT_LIMIT: strict statement budget");
            const auto at=token_.offset;
            if(token_.text=="break"||token_.text=="continue"){
                if(!active_loop)fail("E_VERIFY_UNSUPPORTED: loop exit outside strict while");
                const bool breaking=accept("break");
                if(!breaking)require("continue");
                require(";");
                if(breaking)active_loop->has_break=true;
                else for(const auto& [key,invariant]:active_loop->writes)
                    invariant.require(verified_locals_.at(key),"E_REFINEMENT_BINDING","continue backedge "+key);
                Statement exit{};exit.kind=breaking?Statement::Kind::Break:Statement::Kind::Continue;exit.offset=at;
                body.push_back(std::move(exit));returned=true;continue;
            }
            if(accept("return")){
                auto value=verified_expression(0);
                declared.require(value.type(),"E_REFINEMENT_RETURN","return from "+name);
                guaranteed.require(value.type(),"E_REFINEMENT_POSTCONDITION","ensures of "+name);
                for(auto index:signature.upper_parameters){
                    const auto& parameter=function.parameters[index].name;
                    if(!value.upper_bounds.count(parameter)&&!value.range.at_most(verified_locals_.at(parameter).range))
                        fail("E_REFINEMENT_POSTCONDITION: cannot prove result <= "+parameter);
                }
                require(";");
                if(root)function.result=std::move(value.expression);
                else {
                    Statement stmt{};stmt.kind=Statement::Kind::Return;stmt.offset=at;
                    stmt.expression=std::move(value.expression);body.push_back(std::move(stmt));
                }
                returned=true;continue;
            }
            if(accept("while")){
                auto scan=lexer_;auto tok=token_;
                while(tok.kind!=Kind::End&&tok.text!="{")tok=scan.next();
                if(tok.kind==Kind::End)fail("E_VERIFY_UNSUPPORTED: loop block required");
                unsigned nesting=1;std::unordered_set<std::string> writes;
                tok=scan.next();
                while(nesting&&tok.kind!=Kind::End){
                    auto next=scan.next();
                    if(tok.text=="{")++nesting;
                    else if(tok.text=="}")--nesting;
                    else if(tok.kind==Kind::Identifier&&next.text=="="&&mutable_types.count(std::string(tok.text)))
                        writes.emplace(tok.text);
                    tok=next;
                }
                if(nesting)fail("E_VERIFY_UNSUPPORTED: unterminated loop");
                auto header=verified_locals_;
                const auto slots=strict_slots_;
                for(const auto& key:writes){
                    const auto& invariant=mutable_types.at(key);
                    invariant.require(header.at(key),"E_REFINEMENT_BINDING","loop entry "+key);
                    header.at(key)=invariant;verified_upper_bounds_.at(key).clear();
                }
                for(auto& [key,upper]:verified_upper_bounds_)
                    for(const auto& written:writes)upper.erase(written);
                const auto header_bounds=verified_upper_bounds_;
                auto p=strict_condition(header,0);
                require("{");verified_locals_=std::move(p.yes);
                Statement loop{};loop.kind=Statement::Kind::Loop;loop.offset=at;
                Statement guard{};guard.kind=Statement::Kind::Conditional;guard.offset=at;
                guard.condition=std::move(p.test);
                StrictLoopExitContext loop_exits;
                for(const auto& key:writes)loop_exits.writes.emplace(key,mutable_types.at(key));
                const bool terminal=strict_statement_block(declared,guaranteed,signature,function,name,
                    guard.then_statements,mutable_types,depth+1,false,&loop_exits);
                require("}");
                if(!terminal)for(const auto& key:writes)
                    mutable_types.at(key).require(verified_locals_.at(key),"E_REFINEMENT_BINDING","loop backedge "+key);
                Statement exit{};exit.kind=Statement::Kind::Break;exit.offset=at;
                guard.else_statements.push_back(std::move(exit));
                loop.then_statements.push_back(std::move(guard));
                body.push_back(std::move(loop));
                verified_locals_=loop_exits.has_break?header:std::move(p.no);verified_upper_bounds_=header_bounds;strict_slots_=slots;
                continue;
            }
            if(accept("if")){
                const auto incoming=verified_locals_;const auto bounds=verified_upper_bounds_;
                const auto slots=strict_slots_;
                auto p=strict_condition(incoming,0);
                Statement stmt{};stmt.kind=Statement::Kind::Conditional;stmt.offset=at;stmt.condition=std::move(p.test);
                require("{");verified_locals_=std::move(p.yes);
                const bool yr=strict_statement_block(declared,guaranteed,signature,function,name,
                    stmt.then_statements,mutable_types,depth+1,false,active_loop);
                require("}");
                const auto yes=verified_locals_;const auto ybounds=verified_upper_bounds_;
                verified_locals_=std::move(p.no);verified_upper_bounds_=bounds;strict_slots_=slots;
                bool nr=false;
                if(accept("else")){
                    require("{");
                    nr=strict_statement_block(declared,guaranteed,signature,function,name,
                        stmt.else_statements,mutable_types,depth+1,false,active_loop);
                    require("}");
                }
                const auto no=verified_locals_;const auto nbounds=verified_upper_bounds_;
                verified_locals_=incoming;verified_upper_bounds_=bounds;strict_slots_=slots;
                for(auto& [key,fact]:verified_locals_){
                    const auto& y=yes.at(key);const auto& n=no.at(key);
                    fact=yr?n:nr?y:RefinedQuantity{y.unit,y.range.join(n.range),y.i32};
                    auto upper=yr?nbounds.at(key):ybounds.at(key);
                    if(!yr&&!nr){
                        for(auto it=upper.begin();it!=upper.end();){
                            if(!nbounds.at(key).count(*it))it=upper.erase(it);else ++it;
                        }
                    }
                    verified_upper_bounds_.at(key)=std::move(upper);
                }
                body.push_back(std::move(stmt));returned=yr&&nr;continue;
            }
            const bool immutable=accept("val");
            const bool mut=!immutable&&accept("let");
            if(immutable||mut){
                if(function.locals.size()>=128)fail("E_REFINEMENT_LIMIT: too many strict slots");
                std::string key;RefinedQuantity type;
                const bool inferred=peek_next().text=="=";
                if(peek_next().text==":"){key=identifier();require(":");type=read_refined_type();}
                else if(inferred){if(mut)fail("E_VERIFY_UNSUPPORTED: mutable binding requires explicit type");key=identifier();}
                else{type=read_refined_type();key=identifier();}
                if(key.compare(0,prefix.size(),prefix)==0||strict_arrays_.count(key))fail("E_VERIFY_UNSUPPORTED: reserved or reused strict binding");
                if(token_.text==";")fail("E_MISSING_INITIALIZER: explicit initializer required");
                require("=");
                if(accept("Array")){
                    if(mut||!inferred||verified_locals_.count(key))fail("E_VERIFY_UNSUPPORTED: fixed array requires fresh inferred val");
                    require(".");require("of");require("(");
                    std::vector<std::pair<std::string,VerifiedI64Range>> cells;
                    do{
                        if(cells.size()>=16||function.locals.size()>=128)fail("E_REFINEMENT_LIMIT: fixed array cell budget");
                        auto cell=verified_expression(0);
                        if(!(cell.unit==QuantityUnit()))fail("E_UNIT_DIMENSION: scalar array cell");
                        LocalBinding slot;slot.offset=at;slot.name=std::string(prefix)+std::to_string(function.locals.size());
                        slot.assignable=true;slot.initializer=make_expression(Expression::Kind::Integer,at);
                        slot.initializer->integer=0;
                        Statement stmt{};stmt.kind=Statement::Kind::ScalarWrite;stmt.offset=at;
                        stmt.receiver=slot.name;stmt.expression=std::move(cell.expression);
                        cells.emplace_back(slot.name,cell.range);
                        function.locals.push_back(std::move(slot));body.push_back(std::move(stmt));
                    }while(accept(","));
                    require(")");require(";");
                    auto range=cells.front().second;for(const auto& cell:cells)range=range.join(cell.second);
                    verified_locals_.emplace(key,RefinedQuantity{QuantityUnit(),range,false});
                    verified_upper_bounds_.emplace(key,std::unordered_set<std::string>{});
                    strict_arrays_.emplace(key,std::move(cells));continue;
                }
                auto value=verified_expression(0);require(";");
                if(inferred)type=value.type();
                type.require(value.type(),"E_REFINEMENT_BINDING","binding "+key);
                if(!verified_locals_.emplace(key,RefinedQuantity{type.unit,value.range,type.i32}).second)
                    fail("E_REFINEMENT_DUPLICATE: duplicate strict binding");
                verified_upper_bounds_.emplace(key,std::move(value.upper_bounds));
                if(mut)mutable_types.emplace(key,type);
                // Allocate only inert scalar storage in the entry block.
                // The checked source initializer executes at its lexical statement.
                LocalBinding slot;slot.offset=at;slot.name=std::string(prefix)+std::to_string(function.locals.size());
                slot.assignable=true;slot.initializer=make_expression(Expression::Kind::Integer,at);
                slot.initializer->integer=0;
                strict_slots_[key]=slot.name;
                Statement stmt{};stmt.kind=Statement::Kind::ScalarWrite;stmt.offset=at;
                stmt.receiver=slot.name;stmt.expression=std::move(value.expression);
                function.locals.push_back(std::move(slot));body.push_back(std::move(stmt));continue;
            }
            if(token_.kind==Kind::Identifier&&peek_next().text=="="){
                const auto key=identifier();require("=");
                const auto found=mutable_types.find(key);
                if(found==mutable_types.end())fail("E_VERIFY_UNSUPPORTED: assignment requires mutable scalar");
                auto value=verified_expression(0);require(";");
                found->second.require(value.type(),"E_REFINEMENT_BINDING","assignment "+key);
                verified_locals_.at(key)=RefinedQuantity{found->second.unit,value.range,found->second.i32};
                verified_upper_bounds_.at(key)=std::move(value.upper_bounds);
                Statement stmt{};stmt.kind=Statement::Kind::ScalarWrite;stmt.offset=at;
                stmt.receiver=strict_slots_.at(key);stmt.expression=std::move(value.expression);
                body.push_back(std::move(stmt));continue;
            }
            fail("E_VERIFY_UNSUPPORTED: strict statement not admitted");
        }
        return returned;
    }

    QuantityTerm verified_reference(std::size_t depth) {
        const auto offset = token_.offset;
        const auto name = identifier();
        if (!accept("(")) {
            auto found = verified_locals_.find(name);
            if (found == verified_locals_.end()) fail("E_REFINEMENT_NAME: unknown immutable value '" + name + "'");
            if(const auto a=strict_arrays_.find(name);a!=strict_arrays_.end()){
                if(!accept("["))fail("E_VERIFY_UNSUPPORTED: array cannot escape or be used as scalar");
                auto index=verified_expression(depth+1);require("]");
                if(!(index.unit==QuantityUnit()))fail("E_UNIT_DIMENSION: scalar index required");
                const auto lo=index.range.minimum(),hi=index.range.maximum();
                if(lo<0||hi>=static_cast<std::int64_t>(a->second.size()))fail("E_VERIFY_UNPROVEN: index not proved within receiver bounds");
                if(index.expression->kind!=Expression::Kind::Variable&&index.expression->kind!=Expression::Kind::Integer)
                    fail("E_VERIFY_UNSUPPORTED: fixed index requires local or literal");
                auto read=[&](std::int64_t k){
                    auto x=make_expression(Expression::Kind::Variable,offset);
                    x->name=a->second[static_cast<std::size_t>(k)].first;return x;
                };
                auto value=read(hi);auto range=a->second[static_cast<std::size_t>(hi)].second;
                for(auto k=hi-1;k>=lo;--k){
                    auto test=make_expression(Expression::Kind::Equal,offset);
                    test->left=clone_native_expression(*index.expression);
                    test->right=make_expression(Expression::Kind::Integer,offset);test->right->integer=k;
                    auto next=make_expression(Expression::Kind::Conditional,offset);
                    next->condition=std::move(test);next->when_true=read(k);next->when_false=std::move(value);
                    value=std::move(next);range=range.join(a->second[static_cast<std::size_t>(k)].second);
                }
                return {std::move(value),QuantityUnit(),depth+1,range,{},false};
            }
            auto value = make_expression(Expression::Kind::Variable, offset);
            const auto slot=strict_slots_.find(name);
            value->name = slot==strict_slots_.end()?name:slot->second;
            return {std::move(value), found->second.unit, 0, found->second.range,
                    verified_upper_bounds_.at(name), found->second.i32};
        }
        const auto found = verified_functions_.find(name);
        if (found == verified_functions_.end()) fail("E_REFINEMENT_CALL: expected an earlier verified function");
        const auto& signature = found->second;
        auto call = make_expression(Expression::Kind::Call, offset);
        call->name = signature.lowered_name;
        std::size_t height = 1;
        std::unordered_set<std::string> upper_bounds;
        if (token_.text != ")") {
            do {
                const auto index = call->arguments.size();
                if (index >= signature.parameters.size()) fail("E_REFINEMENT_CALL: incorrect arity");
                auto arg = verified_expression(depth + 1);
                signature.parameters[index].require(arg.type(),
                    "E_REFINEMENT_PRECONDITION", "argument " + std::to_string(index + 1) + " of " + name);
                call->arguments.push_back(std::move(arg.expression));
                if (std::find(signature.upper_parameters.begin(), signature.upper_parameters.end(), index)
                        != signature.upper_parameters.end())
                    upper_bounds.insert(arg.upper_bounds.begin(), arg.upper_bounds.end());
                height = std::max(height, arg.depth + 1);
            } while (accept(","));
        }
        require(")");
        if (call->arguments.size() != signature.parameters.size()) fail("E_REFINEMENT_CALL: incorrect arity");
        if (height >= kMaxNativeExpressionDepth) fail("E_UNIT_LIMIT: quantity expression is too deep");
        return {std::move(call), signature.result.unit, height, signature.result.range,
                std::move(upper_bounds), signature.result.i32};
    }

    QuantityTerm quantity_binary(Expression::Kind kind, std::size_t offset, QuantityTerm left,
                                 QuantityTerm right, QuantityUnit unit) {
        if (strict_i64_) {
            std::string_view op;
            switch (kind) {
                case Expression::Kind::Add: op="+"; break;
                case Expression::Kind::Subtract: op="-"; break;
                case Expression::Kind::Multiply: op="*"; break;
                case Expression::Kind::DivideQuantity: op="/"; break;
                default: fail("E_VERIFY_UNSUPPORTED: unknown strict arithmetic");
            }
            if (!left.range.proves_arithmetic(op,right.range))
                fail("E_VERIFY_UNPROVEN: signed arithmetic may overflow or divide by zero");
        }
        const bool i32 = left.i32 || right.i32;
        const auto carrier = VerifiedI64Range::signed_i32();
        if (i32 && (!carrier.includes(left.range) || !carrier.includes(right.range)))
            fail("E_I32_RANGE: checked i32 arithmetic requires both operands to fit i32");
        const auto depth = (i32 ? 2 : 1) + std::max(left.depth, right.depth);
        if (depth >= kMaxNativeExpressionDepth) fail("E_UNIT_LIMIT: quantity expression is too deep");
        auto expression = make_expression(kind, offset);
        expression->left = std::move(left.expression);
        expression->right = std::move(right.expression);
        VerifiedI64Range result;
        switch (kind) {
            case Expression::Kind::Add: result = left.range.add(right.range); break;
            case Expression::Kind::Subtract: result = left.range.subtract(right.range); break;
            case Expression::Kind::Multiply: result = left.range.multiply(right.range); break;
            case Expression::Kind::DivideQuantity: result = left.range.divide(right.range); break;
            default: throw std::logic_error("unexpected verified arithmetic kind");
        }
        const bool bounded_by_left = (kind == Expression::Kind::Add && right.range.nonpositive())
            || (kind == Expression::Kind::Subtract && right.range.nonnegative())
            || (kind == Expression::Kind::DivideQuantity && left.range.nonnegative()
                && right.range.positive() && right.unit.scalar());
        if (i32) {
            auto checked = make_expression(Expression::Kind::CheckedI32, offset);
            checked->left = std::move(expression);
            expression = std::move(checked);
            result = result.on_normal_result_within(carrier);
        }
        return {std::move(expression), std::move(unit), depth, result,
                bounded_by_left ? std::move(left.upper_bounds) : std::unordered_set<std::string>{}, i32};
    }

    QuantityTerm attach_verified_unit(QuantityTerm term, const std::string& name) {
        auto found = quantity_units_.find(name);
        if (found == quantity_units_.end()) fail("E_UNIT_NAME: unknown unit");
        if (refinement_aliases_.count(name) || name == "int" || name == "i64" || name == "i32")
            fail("E_UNIT_NAME: ambiguous unit and type target");
        if (!term.unit.scalar()) fail("E_UNIT_ATTACHMENT: unit attachment requires dimensionless scale one");
        if (++term.depth >= kMaxNativeExpressionDepth) fail("E_UNIT_LIMIT: quantity expression is too deep");
        term.unit = found->second;
        term.upper_bounds.clear();
        return term;
    }

    QuantityTerm checked_verified_cast(QuantityTerm term, std::size_t offset, bool legacy_unit) {
        const std::string name(token_.text);
        if (legacy_unit && quantity_units_.count(name)) {
            advance();
            return attach_verified_unit(std::move(term), name);
        }
        RefinedQuantity target;
        if (name == "i64") advance();
        else target = read_refined_type();
        return apply_verified_cast(std::move(term), std::move(target), offset);
    }

    QuantityTerm apply_verified_cast(QuantityTerm term, RefinedQuantity target, std::size_t offset) {
        if (target.unit.scalar() && !term.unit.scalar())
            fail("E_UNIT_ERASURE: scalar cast cannot erase units");
        target.unit.require_compatible(term.unit);
        if (strict_i64_ && !target.range.includes(term.range))
            fail("E_VERIFY_UNPROVEN: refinement cast may fail");
        if (++term.depth >= kMaxNativeExpressionDepth)
            fail("E_UNIT_LIMIT: quantity expression is too deep");
        auto checked = make_expression(Expression::Kind::CheckRefinement, offset);
        checked->left = std::move(term.expression);
        for (auto bound : {target.range.minimum(), target.range.maximum()}) {
            auto limit = make_expression(Expression::Kind::Integer, offset);
            limit->integer = bound;
            checked->arguments.push_back(std::move(limit));
        }
        term.expression = std::move(checked);
        term.unit = std::move(target.unit);
        term.range = term.range.on_normal_result_within(target.range);
        term.i32 = target.i32;
        return term;
    }

    QuantityTerm verified_expression(std::size_t depth) {
        auto term = quantity_sum(depth);
        while (token_.text == "as") {
            const auto offset = token_.offset;
            advance();
            if (token_.text == "?") fail("E_REFINEMENT_CAST: optional refinement casts are unsupported");
            term = checked_verified_cast(std::move(term), offset, true);
        }
        return term;
    }

    QuantityTerm quantity_sum(std::size_t depth) {
        auto left = quantity_product(depth);
        while (token_.text == "+" || token_.text == "-") {
            const auto op = token_;
            advance();
            auto right = quantity_product(depth);
            left.unit.require_compatible(right.unit);
            auto unit = left.unit;
            left = quantity_binary(op.text == "+" ? Expression::Kind::Add : Expression::Kind::Subtract,
                op.offset, std::move(left), std::move(right), std::move(unit));
        }
        return left;
    }

    QuantityTerm quantity_product(std::size_t depth) {
        auto left = quantity_atom(depth);
        while (token_.text == "*" || token_.text == "/") {
            const auto op = token_;
            advance();
            auto right = quantity_atom(depth);
            const bool divide = op.text == "/";
            if (!strict_i64_ && divide && !left.i32 && !right.i32 && left.unit.scalar() && right.unit.scalar())
                fail("E_UNIT_SCALAR_DIVISION: two plain int operands use ordinary division");
            auto unit = left.unit.combine(right.unit, divide);
            left = quantity_binary(divide ? Expression::Kind::DivideQuantity : Expression::Kind::Multiply,
                op.offset, std::move(left), std::move(right), std::move(unit));
        }
        return left;
    }

    QuantityTerm quantity_literal(Token number, std::int64_t value) {
        QuantityUnit unit;
        if (token_.text == "<" && token_.offset == number.offset + number.text.size()) {
            advance();
            unit = read_quantity_unit();
            require(">");
            if (token_.text == "." && peek_next().text != "<") {
                advance();
                require("to_unit");
                require("<");
                auto target = read_quantity_unit();
                require(">");
                require("(");
                require(")");
                value = unit.convert_exact(value, target);
                unit = std::move(target);
            }
        }
        auto expression = make_expression(Expression::Kind::Integer, number.offset);
        expression->integer = value;
        return {std::move(expression), std::move(unit), 0, VerifiedI64Range(value, value), {}};
    }

    QuantityTerm quantity_atom(std::size_t depth) {
        auto term = quantity_atom_base(depth);
        while ((token_.text == "." || token_.text == "::") && peek_next().text == "<") {
            const auto offset = token_.offset;
            const bool unit_only = token_.text == ".";
            advance();
            require("<");
            if (unit_only) term = attach_verified_unit(std::move(term), identifier());
            else term = checked_verified_cast(std::move(term), offset, true);
            require(">");
        }
        if (token_.text == "." && peek_next().text == "to_unit" &&
                term.expression->kind == Expression::Kind::Integer && !term.unit.scalar()) {
            advance();
            require("to_unit"); require("<");
            auto target = read_quantity_unit();
            require(">"); require("("); require(")");
            auto value = term.unit.convert_exact(term.expression->integer, target);
            term.expression->integer = value;
            term.unit = std::move(target);
            term.range = VerifiedI64Range(value, value);
        }
        return term;
    }

    QuantityTerm quantity_atom_base(std::size_t depth) {
        if (depth >= kMaxNativeExpressionDepth) fail("E_UNIT_LIMIT: quantity expression is too deep");
        if (token_.text == "<") {
            const auto offset = token_.offset;
            advance();
            RefinedQuantity target;
            if (!accept("i64")) target = read_refined_type();
            require(">");
            return apply_verified_cast(quantity_atom(depth + 1), std::move(target), offset);
        }
        if (accept("(")) {
            auto term = verified_expression(depth + 1);
            require(")");
            return term;
        }
        if (accept("+")) return quantity_atom(depth + 1);
        const auto start = token_;
        if (start.text == "-") {
            const auto number = peek_next();
            if (number.kind == Kind::Integer) {
                std::string digits(number.text);
                digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
                const auto first = digits.find_first_not_of('0');
                if (first != std::string::npos && digits.compare(first, std::string::npos, "9223372036854775808") == 0)
                    return quantity_literal(number, signed_integer_literal());
            }
            advance();
            auto term = quantity_atom(depth + 1);
            if (strict_i64_ && !term.range.proves_negation())
                fail("E_VERIFY_UNPROVEN: signed negation may overflow");
            if (!term.i32) {
                auto negated = make_expression(Expression::Kind::Negate, start.offset);
                negated->left = std::move(term.expression);
                return {std::move(negated), std::move(term.unit), term.depth + 1,
                    VerifiedI64Range(0, 0).subtract(term.range), {}};
            }
            auto unit = term.unit;
            auto zero = make_expression(Expression::Kind::Integer, start.offset);
            zero->integer = 0;
            return quantity_binary(Expression::Kind::Subtract, start.offset,
                {std::move(zero), unit, 0, VerifiedI64Range(0, 0), {}},
                std::move(term), unit);
        }
        if (verified_callable_ && start.kind == Kind::Identifier) return verified_reference(depth);
        if (start.kind != Kind::Integer) fail("E_UNIT_EXPRESSION: expected an integer quantity expression");
        return quantity_literal(start, integer_literal());
    }

    std::unique_ptr<Expression> return_expression() {
        if (!has_quantity_return()) return expression();
        auto term = verified_expression(0);
        if (!term.unit.scalar()) fail("E_UNIT_ERASURE: an unannotated int requires dimensionless scale one");
        return std::move(term.expression);
    }

    std::unique_ptr<Expression> expression() {
        auto value = unary_tuple_pattern_ahead() ? unary_tuple_pattern() : conditional();
        std::size_t stages = 0;
        if (accept("<|")) {
            // Right-associative reverse application lowers to the same
            // checked Call AST as eager |>, with main's 128-stage limit.
            std::vector<std::unique_ptr<Expression>> reverse;
            reverse.push_back(std::move(value));
            do {
                if (++stages > kMaxNativePipelineStages)
                    fail("pipeline exceeds 128 stages");
                reverse.push_back(conditional());
            } while (accept("<|"));
            if (token_.text == "|>")
                fail("E_VALUE_PIPE_DIRECTION: parenthesize mixed |> and <| applications");
            value = std::move(reverse.back());
            for (std::size_t i = reverse.size() - 1; i > 0; --i) {
                auto stage = std::move(reverse[i - 1]);
                if (stage->kind != Expression::Kind::Variable &&
                        stage->kind != Expression::Kind::Call)
                    fail("native scalar pipeline stage must be a named function");
                stage->kind = Expression::Kind::Call;
                stage->pipeline_stage = true;
                stage->arguments.insert(stage->arguments.begin(), std::move(value));
                stage->argument_names.insert(stage->argument_names.begin(), "");
                value = std::move(stage);
            }
        } else {
            while (accept("|>")) {
                if (++stages > kMaxNativePipelineStages)
                    fail("pipeline exceeds 128 stages");
                if (token_.text == "match") {
                    value = value_match_expression(std::move(value));
                    continue;
                }
                auto stage = primary();
                if (stage->kind != Expression::Kind::Variable &&
                        stage->kind != Expression::Kind::Call)
                    fail("native scalar pipeline stage must be a named function");
                // Existing function validation checks arity, names, types,
                // generics and effects. Evaluate the incoming value once.
                stage->kind = Expression::Kind::Call;
                stage->pipeline_stage = true;
                stage->arguments.insert(stage->arguments.begin(), std::move(value));
                stage->argument_names.insert(stage->argument_names.begin(), "");
                value = std::move(stage);
            }
            if (token_.text == "<|")
                fail("E_VALUE_PIPE_DIRECTION: parenthesize mixed |> and <| applications");
        }
        if (token_.text == "<|" && stages != 0)
            fail("E_PIPE_DIRECTION: mixed |> and <| need explicit grouping");
        if (accept("<|")) {
            std::vector<std::unique_ptr<Expression>> reverse_stages;
            reverse_stages.push_back(std::move(value));
            for (;;) {
                if (reverse_stages.size() > kMaxNativeExpressionDepth)
                    fail("native reverse functional pipeline exceeds 64 stages");
                auto right = conditional();
                if (accept("<|")) {
                    reverse_stages.push_back(std::move(right));
                    continue;
                }
                if (token_.text == "|>")
                    fail("E_PIPE_DIRECTION: mixed <| and |> need explicit grouping");
                for (auto it = reverse_stages.rbegin(); it != reverse_stages.rend(); ++it) {
                    auto stage = std::move(*it);
                    if (stage->kind != Expression::Kind::Variable &&
                            stage->kind != Expression::Kind::Call)
                        fail("native reverse pipeline stage must be a named function");
                    stage->kind = Expression::Kind::Call;
                    stage->arguments.insert(stage->arguments.begin(), std::move(right));
                    stage->argument_names.insert(stage->argument_names.begin(), "");
                    right = std::move(stage);
                }
                value = std::move(right);
                break;
            }
        }
        if (token_.text == "pipe" || token_.text == "rpipe")
            fail("NATIVE_ACTOR_PIPE_UNSUPPORTED: pipe flows left-to-right, "
                 "rpipe right-to-left; typed source/sink roles, owned bounded "
                 "stream transport, checked completion, supervisor control "
                 "and native guest lowering are required");
        if (token_.text == "pipe")
            fail("actor pipe expressions require typed roles, supervisor "
                 "exclusion, bounded edge transport and ownership lowering");
        if (token_.text == "rpipe")
            fail("E_ACTOR_PIPE_BACKEND_UNSUPPORTED: 'rpipe' requires reversed typed roles, "
                 "supervisor isolation, bounded edge transport and ownership lowering");
        // '^' is lexed only for the statement-level caret return. After a
        // complete expression it would be infix XOR, which this backend does
        // not lower: keep legacy's reserved-token diagnostic.
        if (token_.kind == Kind::Symbol && token_.text == "^")
            throw std::runtime_error("'^' is reserved and is not AttoLang source syntax; "
                                     "use Integer.bitXor(a, b) at byte "
                                     + std::to_string(token_.offset));
        return value;
    }

    template<class Visit>
    static void scalar_children(const Expression& e, Visit visit) {
        for (const auto* child : {e.left.get(), e.right.get(), e.condition.get(),
                 e.condition_lhs.get(), e.condition_rhs.get(), e.when_true.get(), e.when_false.get()})
            if (child) visit(*child);
        for (const auto& arg : e.arguments) if (arg) visit(*arg);
    }

    // Keep ordered prefixes inside a private scalar call on the selected edge.
    // Capture only bare variables. Never hoist an initializer or checked operation.
    std::unique_ptr<Expression> value_arm() {
        using Kind = Expression::Kind;
        Function helper;
        helper.offset = token_.offset;
        auto end = [&] { return token_.text == "elif" || token_.text == "else" || token_.text == "fi"; };
        for (;;) {
            if (end()) fail("value arm requires a final expression");
            LocalBinding local;
            local.offset = token_.offset;
            if (accept("const")) {
                require("int");
                local.name = identifier();
                require("=");
                local.initializer = expression();
                require(";");
            } else {
                auto value = expression();
                bool comma = accept(",");
                bool semi = !comma && accept(";");
                if ((!comma && !semi) || (semi && end())) {
                    if (helper.locals.empty()) return value;
                    helper.result = std::move(value);
                    break;
                }
                local.initializer = std::move(value);
                local.inferred_scalar = true;
            }
            if (helper.locals.size() >= 32) fail("native value arm prefix limit exceeded");
            helper.locals.push_back(std::move(local));
        }
        if (value_arm_helpers_.size() >= 128) fail("native value arm helper limit exceeded");
        helper.name = "$atto_value_arm$" + std::to_string(value_arm_helpers_.size());
        auto call = make_expression(Kind::Call, helper.offset);
        call->name = helper.name;
        std::unordered_set<std::string> bound;
        auto capture = [&](auto&& self, const Expression& e, std::size_t depth) -> void {
            require_expression_depth(depth, e);
            if (e.kind == Kind::Variable && bound.insert(e.name).second) {
                if (helper.parameters.size() >= 8) fail("native value arm capture limit exceeded");
                Parameter param;
                param.name = e.name;
                helper.parameters.push_back(std::move(param));
                auto arg = make_expression(Kind::Variable, e.offset);
                arg->name = e.name;
                call->arguments.push_back(std::move(arg));
            }
            scalar_children(e, [&](const Expression& child) { self(self, child, depth + 1); });
        };
        for (const auto& local : helper.locals) {
            capture(capture, *local.initializer, 1);
            if (!local.name.empty() && !bound.insert(local.name).second) fail("duplicate native value arm binding");
        }
        capture(capture, *helper.result, 1);
        // CFG places require identifiers. Allocate discard slots only after
        // resolving all source names, so no guest reference can bind to one.
        std::size_t serial = 0;
        for (auto& local : helper.locals) {
            if (!local.name.empty()) continue;
            do { local.name = "atto_discard_" + std::to_string(serial++); }
            while (!bound.insert(local.name).second);
        }
        call->argument_names.resize(call->arguments.size());
        value_arm_helpers_.push_back(std::move(helper));
        return call;
    }

    std::unique_ptr<Expression> conditional() {
        const std::size_t parser_limit = macro_const_parse_depth_ != 0
                ? kMaxNativeExpressionDepth + 16 : kMaxNativeExpressionDepth;
        if (++conditional_depth_ > parser_limit) {
            --conditional_depth_;
            fail("native conditional expression nesting limit exceeded ("
                 + std::to_string(parser_limit) + ")");
        }
        struct ConditionalDepthGuard {
            std::size_t& depth;
            ~ConditionalDepthGuard() { --depth; }
        } depth_guard{conditional_depth_};

        if (token_.text == "if" || token_.text == "ifnot" || token_.text == "unless") {
            const auto offset = token_.offset;
            const bool negated = token_.text != "if";
            advance();
            auto predicate = expression();
            if (negated) {
                auto not_condition = make_expression(Expression::Kind::LogicalNot, offset);
                not_condition->left = std::move(predicate);
                predicate = std::move(not_condition);
            }
            require("then");
            if (token_.text == "break" || token_.text == "continue" || token_.text == "return")
                fail("value if/ifnot/unless branch must produce a value; use 'do if' for control flow");
            auto result = make_expression(Expression::Kind::Conditional, offset);
            result->condition = std::move(predicate);
            result->when_true = value_arm();
            auto* tail = result.get();
            // The existing typed conditional join checks both arms and emits
            // only the selected runtime arm. Extend that tree rather than
            // constructing an eager select or duplicating a predicate.
            for (std::size_t count = 0; token_.text == "elif"; ++count) {
                if (count == 16) fail("native value elif chain exceeds 16 elif arms");
                const auto branch_offset = token_.offset;
                require("elif");
                auto next = make_expression(Expression::Kind::Conditional, branch_offset);
                next->condition = expression();
                require("then");
                if (token_.text == "break" || token_.text == "continue" || token_.text == "return")
                    fail("value if/ifnot/unless branch must produce a value; use 'do if' for control flow");
                next->when_true = value_arm();
                tail->when_false = std::move(next);
                tail = tail->when_false.get();
            }
            require("else");
            if (token_.text == "break" || token_.text == "continue" || token_.text == "return")
                fail("value if/ifnot/unless branch must produce a value; use 'do if' for control flow");
            tail->when_false = value_arm();
            require("fi");
            return result;
        }
        auto condition = logical_or();
        if (!accept("?")) return condition;

        auto result = make_expression(Expression::Kind::Conditional, condition->offset);
        result->condition = std::move(condition);
        result->when_true = ternary_arm();
        require(":");
        result->when_false = ternary_arm();
        return result;
    }

    // A braced arm is never a bare Record or Map literal. Single explicit
    // results use the existing typed branch/PHI lowering; no function return,
    // closure, or new lexical lifetime is introduced.
    std::unique_ptr<Expression> ternary_arm() {
        if (!accept("{")) return conditional();
        if (!accept("return") && !accept("^"))
            fail("E_VALUE_ARM: ternary block requires explicit return or ^; lexical prefixes are not lowered");
        auto value = expression();
        accept(";");
        if (!accept("}"))
            fail("E_VALUE_ARM: single-result ternary block requires closing '}'");
        return value;
    }

    std::unique_ptr<Expression> logical_or() {
        auto left = logical_and();
        while (token_.text == "||") {
            const auto offset = token_.offset;
            advance();
            auto expr = make_expression(Expression::Kind::LogicalOr, offset);
            expr->left = std::move(left);
            expr->right = logical_and();
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> integer_and() {
        auto left = equality();
        while (token_.text == "&") {
            const auto offset = token_.offset;
            advance();
            auto expr = make_expression(Expression::Kind::BitAnd, offset);
            expr->left = std::move(left);
            expr->right = equality();
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> integer_xor() {
        auto left = integer_and();
        // Adjacent ^^ is signed-i64 XOR. Equality binds more tightly,
        // as in the current Java grammar; named Xor remains Boolean.
        while (token_.text == "^^") {
            const auto offset = token_.offset;
            advance();
            auto expr = make_expression(Expression::Kind::BitXor, offset);
            expr->left = std::move(left);
            expr->right = integer_and();
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> integer_or() {
        auto left = integer_xor();
        // Preserve the closing | over delimiter of procedural dispatch.
        while (token_.text == "|" && peek_next().text != "over") {
            const auto offset = token_.offset;
            advance();
            auto expr = make_expression(Expression::Kind::BitOr, offset);
            expr->left = std::move(left);
            expr->right = integer_xor();
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> logical_and() {
        auto left = integer_or();
        while (token_.text == "&&") {
            const auto offset = token_.offset;
            advance();
            auto expr = make_expression(Expression::Kind::LogicalAnd, offset);
            expr->left = std::move(left);
            expr->right = integer_or();
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> equality() {
        auto left = comparison();
        while (token_.text == "==" || token_.text == "eq" ||
                token_.text == "!=" || token_.text == "neq" ||
                token_.text == "!eq") {
            const auto offset = token_.offset;
            const bool equal = token_.text == "==" || token_.text == "eq";
            advance();
            auto expr = make_expression(
                equal ? Expression::Kind::Equal : Expression::Kind::NotEqual, offset);
            expr->left = std::move(left);
            expr->right = comparison();
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> comparison() {
        auto left = shift(); // main: shifts bind tighter than comparison and cast
        while (true) {
            // Match Java comparison precedence. A checked scalar identity cast
            // is a proof, never a numeric/string conversion or a bitcast.
            if (token_.text == "as") {
                const auto offset = token_.offset;
                advance();
                if (accept("?"))
                    fail("native as? requires Option<T> checked-cast lowering");
                auto cast = make_expression(Expression::Kind::Cast, offset);
                if (accept("int")) cast->cast_target = ScalarType::I64;
                else if (accept_boolean_type()) cast->cast_target = ScalarType::Bool;
                else if (accept("string") || accept("String"))
                    cast->cast_target = ScalarType::String;
                else if (token_.kind == Kind::Identifier &&
                        scalar_alias_targets_.count(std::string(token_.text)))
                    cast->cast_target = resolve_scalar_alias(identifier());
                else fail("native checked cast requires a scalar or checked scalar alias; nominal/dynamic casts need runtime type checks");
                cast->left = std::move(left);
                left = std::move(cast);
                continue;
            }
            if (token_.text != "<" && token_.text != "<=" &&
                    token_.text != ">" && token_.text != ">=") break;
            const auto offset = token_.offset;
            const auto op = token_.text;
            advance();
            auto kind = op == "<" ? Expression::Kind::Less
                : op == "<=" ? Expression::Kind::LessEqual
                : op == ">" ? Expression::Kind::Greater
                : Expression::Kind::GreaterEqual;
            auto expr = make_expression(kind, offset);
            expr->left = std::move(left);
            expr->right = shift();
            left = std::move(expr);
        }
        return left;
    }

    // atto-spec bitwise-and-stream-operators-v1: shift binds less tightly
    // than additive and more tightly than comparison. `<<<` is left shift,
    // `>>>` logical right shift and the infix word `ashr` arithmetic right
    // shift. `<<`/`>>` are typed channel/stream I/O, never shifts; native
    // channel I/O is not lowered, so they fail closed. The lexer keeps '<'
    // and '>' as single tokens so nested generic closers stay distinct.
    // `<<<=`, `>>>=` (the lexer keeps `<=`/`>=` whole, so these arrive as
    // adjacent `<` `<` `<=` and `>` `>` `>=`) and the contextual `ashr=`.
    // Consumes the operator only on an exact adjacent match.
    bool accept_compound_shift(Expression::Kind& kind) {
        Lexer lookahead = lexer_;
        const Token second = lookahead.next();
        if (token_.kind == Kind::Identifier && token_.text == "ashr"
                && second.text == "=" && second.offset == token_.offset + 4) {
            advance(); advance();
            kind = Expression::Kind::ShiftRight;
            return true;
        }
        if (token_.text != "<" && token_.text != ">") return false;
        const Token third = lookahead.next();
        const bool left = token_.text == "<";
        const std::string_view closer = left ? "<=" : ">=";
        if (second.text != token_.text || second.offset != token_.offset + 1
                || third.text != closer || third.offset != second.offset + 1)
            return false;
        for (int n = 0; n < 3; ++n) advance();
        kind = left ? Expression::Kind::ShiftLeft : Expression::Kind::ShiftUnsignedRight;
        return true;
    }

    std::unique_ptr<Expression> shift() {
        auto left = additive();
        for (;;) {
            const auto offset = token_.offset;
            Expression::Kind kind;
            if (token_.kind == Kind::Identifier && token_.text == "ashr") {
                advance();
                kind = Expression::Kind::ShiftRight;
            } else {
                const bool left_shift = token_.text == "<";
                if (!left_shift && token_.text != ">") break;
                const Token next = peek_next();
                if (next.text != token_.text || next.offset != token_.offset + 1)
                    break; // `x > > y` is two comparisons, never a shift.
                Lexer lookahead = lexer_;
                (void)lookahead.next();
                const Token third = lookahead.next();
                if (third.text != token_.text || third.offset != next.offset + 1)
                    fail(std::string("'") + (left_shift ? "<<" : ">>")
                         + "' is typed channel/stream I/O, not a bit shift, and native"
                           " channel I/O lowering is not available; use '<<<', '>>>' or 'ashr'");
                for (int n = 0; n < 3; ++n) advance();
                kind = left_shift ? Expression::Kind::ShiftLeft
                                  : Expression::Kind::ShiftUnsignedRight;
            }
            auto expr = make_expression(kind, offset);
            expr->left = std::move(left);
            expr->right = additive();
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> additive() {
        auto left = product();
        while (token_.text == "+" || token_.text == "-") {
            const auto offset = token_.offset;
            const auto op = token_.text;
            advance();
            auto expr = make_expression(op == "+" ? Expression::Kind::Add
                                                 : Expression::Kind::Subtract, offset);
            expr->left = std::move(left);
            expr->right = product();
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> product() {
        auto left = unary();
        while (token_.text == "*" || token_.text == "/" || token_.text == "%") {
            // Signed int/int truncates toward zero. Preserve literal diagnostics;
            // ordinary dynamic scalar division has a checked terminal fault edge.
            if (token_.text == "%")
                fail("'%' is reserved and is not AttoLang source syntax; "
                     "use Integer.rem(a, b) or Integer.mod(a, b)");
            const bool division = token_.text == "/";
            const auto offset = token_.offset;
            advance();
            auto right = unary();
            if (division) {
                const auto signed_literal = [](const Expression& value)
                        -> std::optional<std::int64_t> {
                    using K = Expression::Kind;
                    if (value.kind == K::Integer) return value.integer;
                    if (value.kind == K::Negate && value.left &&
                            value.left->kind == K::Integer &&
                            value.left->integer != std::numeric_limits<std::int64_t>::min())
                        return -value.left->integer;
                    return std::nullopt;
                };
                const auto a = signed_literal(*left);
                const auto b = signed_literal(*right);
                if (a && b) {
                    if (*b == 0)
                        fail("E_DIVISION_BY_ZERO: signed integer divisor is zero");
                    if (*a == std::numeric_limits<std::int64_t>::min() && *b == -1)
                        fail("E_DIVISION_OVERFLOW: signed integer quotient exceeds i64");
                    auto quotient = make_expression(Expression::Kind::Integer, offset);
                    quotient->integer = *a / *b;
                    left = std::move(quotient);
                    continue;
                }
                if (left->kind == Expression::Kind::Boolean || right->kind == Expression::Kind::Boolean ||
                    left->kind == Expression::Kind::String || right->kind == Expression::Kind::String)
                    fail("E_DIVISION_PROFILE_UNSUPPORTED: signed division requires integer operands");
            }
            auto expr = make_expression(division ? Expression::Kind::Divide : Expression::Kind::Multiply, offset);
            expr->left = std::move(left);
            expr->right = std::move(right);
            left = std::move(expr);
        }
        return left;
    }

    std::unique_ptr<Expression> unary() {
        if (token_.text == "suspends" || token_.text == "suspend") {
            // Suspends lambdas execute on their caller's Task, but require
            // typed suspension-effect call sites and heap continuation state.
            // Never emit scalar IR as though they were ordinary functions.
            Lexer lookahead = lexer_;
            const auto following = lookahead.next().text;
            if (following == "|")
                fail("native suspends lambda effect lowering unsupported: caller continuation required");
            if (following == "(") {
                int nesting = 1;
                for (int tokens = 0; nesting > 0 && tokens < 128; ++tokens) {
                    const auto next = lookahead.next().text;
                    if (next == "(") ++nesting;
                    else if (next == ")") --nesting;
                    else if (next.empty()) break;
                }
                if (nesting == 0 && lookahead.next().text == "->")
                    fail("native suspends lambda effect lowering unsupported: caller continuation required");
            }
        }
        if (token_.text == "async") {
            // Java distinguishes ordinary async lambdas (Future<R>)
            // from whole-body async task lambdas (Task<R>). Native
            // bootstrap does not have typed closure frames, capture
            // ownership or awaitable Task/Future continuations. Reject
            // explicitly before emitting even partial LLVM IR.
            Lexer lookahead = lexer_;
            const auto next = lookahead.next().text;
            if (next == "|") {
                fail("native async Future lambda lowering unsupported: closure and suspension required");
            }
            if (next == "task" && lookahead.next().text == "|") {
                fail("native async task lambda lowering unsupported: owned captures and scheduler required");
            }
        }
        if (token_.text == "task") {
            Lexer next = lexer_;
            if (next.next().text == "{")
                fail("native execution task lowering unsupported: Task block capture ownership, scheduler and cancellation required");
        }
        if (token_.text == "nb") {
            Lexer next = lexer_;
            const auto following = next.next().text;
            if (following == "task") {
                // Accepted source spelling. Native Task execution remains
                // fail-closed until ownership, quiescence and cancellation land.
                fail("native execution task lowering unsupported: Task block capture ownership, scheduler and cancellation required");
            }
            if (following == "{")
                fail("native execution task lowering unsupported: Task block capture ownership, scheduler and cancellation required");
        }
        const std::size_t parser_limit = macro_const_parse_depth_ != 0
                ? kMaxNativeExpressionDepth + 16 : kMaxNativeExpressionDepth;
        if (++expression_depth_ > parser_limit) {
            --expression_depth_;
            fail("native expression nesting limit exceeded ("
                 + std::to_string(parser_limit) + ")");
        }
        struct DepthGuard {
            std::size_t& depth;
            ~DepthGuard() { --depth; }
        } depth_guard{expression_depth_};

        // A quoted operator or keyword is a literal, not a prefix operator.
        if (token_.kind == Kind::String || token_.kind == Kind::Template || token_.kind == Kind::PipeString)
            return primary();

        if (token_.text == "trap" || token_.text == "trap!") {
            const auto offset = token_.offset;
            advance();
            auto payload = unary(); // prefix precedence, evaluated once
            // Admit existing Result references and nested traps for nominal
            // resolution, without admitting calls, allocations or effects.
            // The resolver erases the redundant trap only for checked Result
            // values; scalar variables and owned compound payloads stay closed.
            if (!native_trap_pure_integer(*payload) &&
                    payload->kind != Expression::Kind::Variable &&
                    !(payload->kind == Expression::Kind::SumConstruct && payload->trap_origin))
                fail("native trap operand unsupported: only pure integer literals and checked arithmetic are lowered, or existing Result values");
            auto result = make_expression(Expression::Kind::SumConstruct, offset);
            result->name = "Ok"; // trap yields Result<int, Error> (spec ch. 7)
            result->trap_origin = true;
            result->arguments.push_back(std::move(payload));
            return result;
        }
        // Preferred contextual ownership prefixes lower into the existing
        // Copy/DeepCopy/Take/Borrow/BorrowMut/Share expression kinds and checker.
        // Only the verb must touch '!'; the operand may be separated by trivia.
        {
            bool mutable_borrow = token_.text == "mut";
            const auto start = token_.offset;
            std::string operation(token_.text);
            Lexer probe = lexer_;
            if (mutable_borrow) {
                const Token verb = probe.next();
                operation = std::string(verb.text);
                if (operation == "borrow") {
                    const Token marker = probe.next();
                    if (marker.text == "!" &&
                            marker.offset == verb.offset + verb.text.size()) {
                        advance(); // mut
                        advance(); // borrow
                        require("!");
                        if (token_.text == "mut")
                            fail("duplicate mutable borrow qualifier");
                        auto result = make_expression(Expression::Kind::BorrowMut, start);
                        result->left = unary();
                        return result;
                    }
                }
            } else if (operation == "copy" || operation == "take" ||
                       operation == "borrow" || operation == "share") {
                const Token marker = probe.next();
                if (marker.text == "!" &&
                        marker.offset == token_.offset + token_.text.size()) {
                    const bool deep_copy = operation == "copy" &&
                            source_.substr(marker.offset, 2) == "!!";
                    advance();
                    require("!");
                    if (deep_copy) require("!");
                    // Canonical mutable borrowing puts the qualifier after
                    // the attached bang: borrow! mut value.
                    const bool canonical_mutable_borrow =
                            operation == "borrow" && accept("mut");
                    if (canonical_mutable_borrow && token_.text == "mut")
                        fail("duplicate mutable borrow qualifier");
                    auto result = make_expression(
                        deep_copy ? Expression::Kind::DeepCopy :
                        operation == "copy" ? Expression::Kind::Copy :
                        operation == "take" ? Expression::Kind::Take :
                        operation == "share" ? Expression::Kind::Share :
                        canonical_mutable_borrow ? Expression::Kind::BorrowMut :
                        Expression::Kind::Borrow, start);
                    result->left = unary();
                    return result;
                }
            }
        }
        if (token_.text == "rt") {
            const auto offset = token_.offset;
            advance();
            reject_unlowered_rt_fail();

            bool mutable_borrow = false;
            std::string operation(token_.text);
            if (operation == "mut") {
                advance();
                if (token_.text == "share") {
                    // A source spelling alone never proves a native shared
                    // allocation domain or a guarded SharedMutex<T> handle.
                    // Reject before evaluating the operand or emitting IR.
                    fail("native rt mut share requires verified SharedMutex<T> capability, "
                         "guarded lowering and allocation-domain proof; refusing unsynchronized alias");
                }
                if (token_.text != "borrow")
                    fail("'rt mut' only supports borrowing; use 'rt mut borrow value'");
                operation = "borrow";
                mutable_borrow = true;
            }
            if (operation == "cooperate") {
                throw std::runtime_error(
                            "native rt cooperate requires verified heap-owned continuation lowering"
                            " at byte " + std::to_string(token_.offset));
            }
            if (operation == "ref" || operation == "deref" ||
                operation == "unref" || operation == "raw") {
                fail("pointer-style rt operation is not valid Oreslang source; "
                     "use rt copy/share/take/borrow or rt mut borrow");
            }
            if (operation != "borrow" && operation != "copy" &&
                operation != "take" && operation != "share") {
                fail("unsupported native rt operation; suspension/ownership lowering is unavailable");
            }
            advance();
            // Preserve both historical rt orders as checked BorrowMut.
            // Canonical source is borrow! mut; the alias does not add rights.
            if (!mutable_borrow && operation == "borrow" &&
                    token_.text == "mut") {
                mutable_borrow = true;
                advance();
            }
            if (mutable_borrow && token_.text == "mut")
                fail("duplicate mutable borrow qualifier");
            auto result = make_expression(
                operation == "copy" ? Expression::Kind::Copy :
                operation == "take" ? Expression::Kind::Take :
                operation == "share" ? Expression::Kind::Share :
                mutable_borrow ? Expression::Kind::BorrowMut : Expression::Kind::Borrow,
                offset);
            if (accept("(")) {
                result->left = expression();
                require(")");
            } else {
                result->left = unary();
            }
            return result;
        }
        if (token_.text == "+") {
            // Unary plus is an int-only identity, not a truthy or String
            // coercion. Reuse typed addition with a side-effect-free zero
            // operand: the existing scalar checker then rejects +bool and
            // +String before any LLVM IR is published. Nested plus remains
            // subject to the same expression-depth budget as unary minus.
            const auto offset = token_.offset;
            advance();
            auto expr = make_expression(Expression::Kind::Add, offset);
            expr->left = make_expression(Expression::Kind::Integer, offset);
            expr->left->integer = 0;
            expr->right = unary();
            return expr;
        }
        if (token_.text == "-") {
            const auto offset = token_.offset;
            advance();
            // Exact i64 minimum has positive magnitude 2^63, so it cannot
            // first pass the positive signed-literal parser. Keep the
            // exception local to a directly negated, valid decimal token.
            // Padded leading-zero spellings are valid only when separated
            // by a digit on both sides of each underscore.
            if (token_.kind == Kind::Integer) {
                std::string digits(token_.text);
                if (!digits.empty() && digits.back() != '_' &&
                    digits.find("__") == std::string::npos) {
                    digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
                    // Zero-padded decimal spellings denote the same magnitude.
                    // Removing the padding only inside the direct-negation
                    // exception preserves all positive i64 overflow checks.
                    digits.erase(0, digits.find_first_not_of('0'));
                    if (digits == "9223372036854775808") {
                        auto expr = make_expression(Expression::Kind::Integer, offset);
                        expr->integer = std::numeric_limits<std::int64_t>::min();
                        advance();
                        return expr;
                    }
                }
            }
            auto expr = make_expression(Expression::Kind::Negate, offset);
            expr->left = unary();
            return expr;
        }
        if (token_.text == "!" || token_.text == "\xc2\xac") {
            const auto offset = token_.offset;
            advance();
            auto expr = make_expression(Expression::Kind::LogicalNot, offset);
            expr->left = unary();
            return expr;
        }
        return primary();
    }

    std::unique_ptr<Expression> dispatch_value_arm(std::string_view construct) {
        require("{");
        const bool compatibility_return = accept_return_marker();
        auto value = expression();
        require(";");
        if (token_.text != "}") {
            fail(std::string(construct) +
                 " value arm requires exactly one result expression");
        }
        require("}");
        (void)compatibility_return; // Historical return-expression arm-result spelling.
        return value;
    }

    ScalarType parse_dispatch_scalar_result_type() {
        if (token_.kind != Kind::Identifier)
            fail("native value dispatch requires a scalar result type");
        if (accept("int")) return ScalarType::I64;
        if (accept("bool")) return ScalarType::Bool;
        if (accept("string") || accept("String")) return ScalarType::String;
        fail("native value match result annotation supports int, bool or String");
    }

    std::optional<ScalarType> consume_optional_value_match_result_type() {
        if (!accept("<")) return std::nullopt;
        const auto type = parse_dispatch_scalar_result_type();
        require(">");
        return type;
    }

    // Reuse the existing checked identity-only scalar typing expression.
    // Its validator requires the exact operand type; no runtime conversion
    // is admitted. Apply to each arm before lowering the conditional join.
    std::unique_ptr<Expression> constrain_dispatch_result(
            std::unique_ptr<Expression> value, std::optional<ScalarType> type) {
        if (!type) return value;
        auto proof = make_expression(Expression::Kind::Cast, value->offset);
        proof->cast_target = *type;
        proof->left = std::move(value);
        return proof;
    }

    std::unique_ptr<Expression> value_switch_expression() {
        const auto offset = token_.offset;
        require("switch");
        auto subject = expression();
        if (!native_pure_scalar_tree(*subject))
            fail("native value switch subject must be a replay-safe scalar expression");

        struct Arm {
            std::unique_ptr<Expression> condition;
            std::unique_ptr<Expression> value;
        };
        std::vector<Arm> arms;
        std::unique_ptr<Expression> fallback;
        std::unordered_set<std::string> seen;

        while (token_.text != "end") {
            if (arms.size() >= 32)
                fail("native value switch arm limit exceeded (32)");
            if (accept("case")) {
                if (fallback)
                    fail("native value switch case cannot appear after default");
                std::unique_ptr<Expression> condition;
                do {
                    auto constant = expression();
                    const std::string key = native_dispatch_constant_key(*constant);
                    if (key.empty())
                        fail("native value switch case must be a scalar compile-time constant");
                    if (!seen.insert(key).second)
                        fail("duplicate native value switch case");
                    condition = native_dispatch_or(
                        std::move(condition),
                        native_dispatch_equal(*subject, *constant),
                        constant->offset);
                } while (accept(","));
                require("->");
                arms.push_back({
                    std::move(condition),
                    dispatch_value_arm("native value switch")
                });
                continue;
            }
            if (accept("default")) {
                if (fallback)
                    fail("native value switch can contain only one default arm");
                require("->");
                fallback = dispatch_value_arm("native value switch");
                continue;
            }
            fail("expected 'case', 'default', or 'end' in native value switch");
        }
        require("end");
        if (!fallback)
            fail("native value switch requires a default arm");

        auto result = std::move(fallback);
        for (auto it = arms.rbegin(); it != arms.rend(); ++it) {
            auto conditional = make_expression(
                Expression::Kind::Conditional, offset);
            conditional->condition = std::move(it->condition);
            conditional->when_true = std::move(it->value);
            conditional->when_false = std::move(result);
            result = std::move(conditional);
        }
        return result;
    }

    struct NativeStructuralFieldTest {
        std::unique_ptr<Expression> condition;
        std::string field;
        std::string key;
    };

    NativeStructuralFieldTest checked_native_structural_field_test(
            const Expression& subject) {
        const auto at = token_.offset;
        require("structural"); require("~"); require("(");
        std::string field = identifier();
        require(":");
        auto literal = expression();
        const std::string key = native_dispatch_constant_key(*literal);
        if (key.empty()) {
            fail("native structural field pattern requires a scalar literal, never a binding");
        }
        if (accept(",")) {
            fail("native structural field pattern supports exactly one field");
        }
        require(")");
        if (token_.text == "when" || token_.text == "as") {
            fail("native structural field guards/bindings await checked ownership lowering");
        }
        if (subject.kind != Expression::Kind::Variable) {
            fail("native structural field pattern requires a stack-constructed const class local");
        }
        const auto owned = class_literal_locals_.find(subject.name);
        if (owned == class_literal_locals_.end()) {
            fail("native structural field pattern requires a stack-constructed const class local");
        }
        const auto klass = public_class_fields_.find(owned->second);
        if (klass == public_class_fields_.end()) {
            fail("native structural field pattern class layout not statically proven");
        }
        const auto slot = klass->second.find(field);
        if (slot == klass->second.end()) {
            fail("native structural field pattern requires a declared public primitive field");
        }
        const bool compatible = (slot->second == ScalarType::I64 && key.rfind("int:", 0) == 0)
            || (slot->second == ScalarType::Bool && key.rfind("bool:", 0) == 0);
        if (!compatible) {
            fail("native structural field pattern literal type does not match declared field");
        }
        auto projection = make_expression(Expression::Kind::Field, at);
        projection->left = clone_native_expression(subject);
        projection->name = field;
        return {native_dispatch_equal(*projection, *literal), std::move(field), key};
    }

    std::unique_ptr<Expression> value_match_expression(std::unique_ptr<Expression> injected = nullptr) {
        const auto offset = token_.offset;
        require("match");
        const auto declared_result = consume_optional_value_match_result_type();
        const bool pipeline = static_cast<bool>(injected);
        auto subject = pipeline ? std::move(injected) : expression();
        // Conditional lowering clones its subject. Until a dedicated match
        // temporary exists, admit only trivial immutable-observation forms
        // in pipeline position, not calls, arithmetic or compound stages.
        if (pipeline && subject->kind != Expression::Kind::Integer &&
                subject->kind != Expression::Kind::Boolean &&
                subject->kind != Expression::Kind::Variable)
            fail("native pipeline match requires a literal or local subject until once-only lowering exists");
        if (!native_pure_scalar_tree(*subject))
            fail("native value match subject must be a replay-safe scalar expression");
        require("over");
        const bool braced = accept("{");
        const std::string_view close = braced ? "}" : "end";
        auto arm_value = [&]() {
            const auto leading = consume_optional_value_match_result_type();
            if (leading && declared_result && *leading != *declared_result)
                fail("native value match arm result annotation conflicts with declared match result");
            auto result = token_.text == "{"
                ? dispatch_value_arm("native value match") : expression();
            if (!accept(",")) accept(";");
            return constrain_dispatch_result(std::move(result),
                leading ? leading : declared_result);
        };

        struct Arm {
            std::unique_ptr<Expression> condition;
            std::unique_ptr<Expression> value;
            std::string key;
        };
        std::vector<Arm> arms;
        std::unique_ptr<Expression> fallback;
        std::unordered_set<std::string> seen;
        std::string structural_field;
        bool wildcard_fallback = false;
        bool exhaustive_type_fallback = false;

        while (token_.text != close) {
            if (arms.size() + (fallback ? 1u : 0u) >= 32)
                fail("native value match arm limit exceeded (32)");
            // All three spellings designate one fallback, evaluated after concrete arms.
            const bool bare_default = accept("default");
            if (!bare_default && token_.text != "is") require("on");
            // Keep established ordinary value-match fallback spelling and
            // precedence. The restricted new pipeline profile keeps its
            // explicitly tested final-fallback syntax.
            if (pipeline && !bare_default && token_.text == "default")
                fail("native value match fallback must use 'default ->' without 'on'");
            const bool on_default = !bare_default && accept("default");
            const bool wildcard = !bare_default && !on_default && accept("_");
            if (bare_default || on_default || wildcard) {
                if (fallback)
                    fail("native value match can contain only one default arm");
                if (token_.text == "when" || token_.text == "as")
                    fail("native value match default arm cannot have a guard or binding");
                require("->");
                wildcard_fallback = wildcard;
                fallback = arm_value();
                continue;
            }
            if (fallback && (pipeline || exhaustive_type_fallback || token_.text == "is"))
                fail(wildcard_fallback ? "native value match wildcard arm must be last"
                                       : "native value match default arm must be last");
            if (accept("is")) {
                // Only literal subjects have an exact type at this parser stage.
                // Do not infer a local's type or drop an effectful scrutinee.
                const bool proven_int = subject->kind == Expression::Kind::Integer;
                const bool proven_bool = subject->kind == Expression::Kind::Boolean;
                if (!((proven_int && accept("int")) || (proven_bool && accept("bool"))))
                    fail("native type match requires a statically proven int or bool literal subject");
                if (token_.text == "as" || token_.text == "when")
                    fail("native scalar type match binding/guard requires dedicated pattern lowering");
                require("->");
                // The statically proven type exhausts all remaining values.
                // Prior literal tests retain source priority.
                wildcard_fallback = true;
                exhaustive_type_fallback = true;
                fallback = arm_value();
                continue;
            }
            if (token_.text == "struct" ||
                    (token_.text == "structural" && peek_next().text != "~"))
                fail("native structural match expression requires verified shape-pattern lowering");
            if (token_.text == "structural") {
                auto field_test = checked_native_structural_field_test(*subject);
                if (!structural_field.empty() && structural_field != field_test.field) {
                    fail("native ordinary structural match cannot prove differently named field arms disjoint");
                }
                structural_field = field_test.field;
                if (!seen.insert("field:" + field_test.field + ":" + field_test.key).second) {
                    fail("duplicate native structural field match pattern");
                }
                require("->");
                arms.push_back({
                    std::move(field_test.condition),
                    arm_value(),
                    "field:" + field_test.field + ":" + field_test.key
                });
                continue;
            }
            if (subject->kind == Expression::Kind::Variable &&
                    class_literal_locals_.count(subject->name)) {
                fail("native class match requires explicit checked structural field patterns");
            }
            if (token_.text == "~")
                fail("native structural field pattern requires checked typed aggregate lowering");
            auto constant = expression();
            const std::string key = native_dispatch_constant_key(*constant);
            if (key.empty())
                fail("native scalar value match supports literal patterns or '_'");
            if (!seen.insert(key).second)
                fail("duplicate native value match pattern");
            if (token_.text == "as" || token_.text == "when")
                fail("native scalar value match binding/guard patterns require dedicated pattern lowering");
            require("->");
            arms.push_back({
                native_dispatch_equal(*subject, *constant),
                arm_value(),
                key
            });
        }
        require(close);
        if (pipeline && arms.empty() && subject->kind == Expression::Kind::Variable)
            fail("native pipeline match default-only local requires checked subject evaluation");

        // Bool true/false is statically exhaustive; other scalar matches need
        // an explicit wildcard so there is always an ARM_RESULT value.
        if (!fallback) {
            if (arms.size() == 2 &&
                    seen.count("bool:true") && seen.count("bool:false")) {
                auto false_arm = std::find_if(
                    arms.begin(), arms.end(),
                    [](const Arm& arm) { return arm.key == "bool:false"; });
                fallback = std::move(false_arm->value);
                arms.erase(false_arm);
            } else {
                fail("native value match requires wildcard '_' fallback unless bool true/false is exhaustive");
            }
        }

        auto result = std::move(fallback);
        for (auto it = arms.rbegin(); it != arms.rend(); ++it) {
            auto conditional = make_expression(
                Expression::Kind::Conditional, offset);
            conditional->condition = std::move(it->condition);
            conditional->when_true = std::move(it->value);
            conditional->when_false = std::move(result);
            result = std::move(conditional);
        }
        return result;
    }


    [[noreturn]] void gpu_launch_parse_error(const char* code,
                                              const char* detail,
                                              std::size_t at) const {
        throw std::runtime_error(std::string(code) + ": " + detail +
                "; no implicit CPU fallback at byte " + std::to_string(at));
    }

    // G1c: actual native lexer tokens -> immutable source launch MIR.
    // Compiler/codegen remains closed until kernel types, capabilities,
    // ownership, and completion events have been proven independently.
    std::string gpu_launch_symbol(const char* code, const char* what) {
        if (token_.kind != Kind::Identifier || reserved(token_.text))
            gpu_launch_parse_error(code, what, token_.offset);
        std::string symbol(token_.text);
        advance();
        while (accept(".")) {
            if (token_.kind != Kind::Identifier || reserved(token_.text))
                gpu_launch_parse_error(code, "malformed qualified symbol", token_.offset);
            symbol += ".";
            symbol += token_.text;
            advance();
        }
        if (symbol.size() > 256)
            gpu_launch_parse_error(code, "GPU symbol exceeds 256 bytes", token_.offset);
        return symbol;
    }

    gpu::source_mir::I64 gpu_launch_i64(unsigned depth = 0) {
        if (depth > 16)
            gpu_launch_parse_error("GPU-LAUNCH-003", "geometry expression too deep", token_.offset);
        if (token_.text == "-" || token_.text == "await" || token_.text == "gpu")
            gpu_launch_parse_error("GPU-LAUNCH-003", "negative/effectful geometry", token_.offset);
        if (token_.kind == Kind::Integer) {
            std::string digits(token_.text);
            if (digits.empty() || digits.front() == '_' || digits.back() == '_' ||
                    digits.find("__") != std::string::npos)
                gpu_launch_parse_error("GPU-LAUNCH-003", "invalid integer separators", token_.offset);
            digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
            std::int64_t result = 0;
            const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), result);
            if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size())
                gpu_launch_parse_error("GPU-LAUNCH-003", "signed i64 geometry overflow", token_.offset);
            advance();
            return gpu::source_mir::I64::constant(result);
        }
        if (token_.kind != Kind::Identifier || reserved(token_.text))
            gpu_launch_parse_error("GPU-LAUNCH-003", "geometry needs i64 symbol/constant", token_.offset);
        const auto symbol = std::string(token_.text);
        advance();
        if (accept("(")) {
            if (symbol != "ceil_div")
                gpu_launch_parse_error("GPU-LAUNCH-003", "host calls forbidden in geometry", token_.offset);
            auto first = gpu_launch_i64(depth + 1);
            if (!accept(",")) gpu_launch_parse_error("GPU-LAUNCH-003", "ceil_div needs 2 args", token_.offset);
            auto second = gpu_launch_i64(depth + 1);
            if (!accept(")")) gpu_launch_parse_error("GPU-LAUNCH-003", "ceil_div missing ')'", token_.offset);
            return gpu::source_mir::I64::ceil_div(std::move(first), std::move(second));
        }
        return gpu::source_mir::I64::named(symbol);
    }

    std::vector<gpu::source_mir::I64> gpu_launch_axes(bool logical) {
        if (!accept("[")) gpu_launch_parse_error("GPU-LAUNCH-003", "geometry needs '['", token_.offset);
        std::vector<gpu::source_mir::I64> axes;
        do {
            if (axes.size() >= 3)
                gpu_launch_parse_error("GPU-LAUNCH-003", "too many geometry axes", token_.offset);
            axes.push_back(gpu_launch_i64());
        } while (accept(","));
        if (!accept("]")) gpu_launch_parse_error("GPU-LAUNCH-003", "geometry missing ']'", token_.offset);
        if (!logical && axes.size() != 3)
            gpu_launch_parse_error("GPU-LAUNCH-003", "physical grid/block needs exactly 3 axes", token_.offset);
        while (axes.size() < 3) axes.push_back(gpu::source_mir::I64::constant(1));
        return axes;
    }


    // Compile-time source-signature admission only. The kernel body is a
    // bounded balanced-token envelope, NOT a validated executable GPU HIR.
    // Any compilation unit containing gpu fnc remains closed at parse end.
    void gpu_kernel_source_declaration() {
        accept("pub");
        require("gpu");
        require("fnc");
        const auto name = gpu_launch_symbol("GPU-LAUNCH-001", "invalid GPU kernel name");
        if (gpu_kernel_source_signatures_.size() >= 512)
            gpu_launch_parse_error("GPU-LAUNCH-001", "GPU kernel declaration budget exceeded", token_.offset);
        if (!accept("("))
            gpu_launch_parse_error("GPU-LAUNCH-001", "GPU kernel needs parameter list", token_.offset);
        gpu::source_link::Signature sig;
        sig.symbol = name;
        if (!accept(")")) {
            do {
                if (sig.parameters.size() >= 64)
                    gpu_launch_parse_error("GPU-LAUNCH-001", "GPU kernel has more than 64 parameters", token_.offset);
                gpu::typed_ir::Parameter type;
                if (accept("f32")) {
                    type = gpu::typed_ir::Parameter::F32;
                } else if (accept("int") || accept("i64")) {
                    type = gpu::typed_ir::Parameter::I64;
                } else if (accept("u64")) {
                    type = gpu::typed_ir::Parameter::U64;
                } else {
                    const bool ro = accept("GpuReadBuffer");
                    const bool wo = !ro && accept("GpuWriteBuffer");
                    const bool array = !ro && !wo && accept("GpuArray");
                    if (!ro && !wo && !array)
                        gpu_launch_parse_error("GPU-LAUNCH-002",
                            "unsupported GPU parameter type (requires f32, int/i64, u64 or f32 device view)",
                            token_.offset);
                    if (!accept("<") || !accept("f32") || !accept(">"))
                        gpu_launch_parse_error("GPU-LAUNCH-002", "device views require f32 element", token_.offset);
                    const bool mutable_view = accept("mut");
                    if ((ro && mutable_view) || (wo && mutable_view))
                        gpu_launch_parse_error("GPU-LAUNCH-002", "buffer mutability is encoded in view type", token_.offset);
                    type = (wo || (array && mutable_view))
                        ? gpu::typed_ir::Parameter::WriteF32
                        : gpu::typed_ir::Parameter::ReadF32;
                }
                if (token_.kind != Kind::Identifier || reserved(token_.text))
                    gpu_launch_parse_error("GPU-LAUNCH-001", "GPU parameter needs name", token_.offset);
                std::string param(token_.text);
                advance();
                sig.parameters.push_back({std::move(param), type});
            } while (accept(","));
            if (!accept(")"))
                gpu_launch_parse_error("GPU-LAUNCH-001", "unterminated GPU parameter list", token_.offset);
        }
        if (!accept(":")) {
            if (!accept("=") || !accept(">"))
                gpu_launch_parse_error("GPU-LAUNCH-001", "GPU kernel must return void", token_.offset);
        }
        if (!accept("void"))
            gpu_launch_parse_error("GPU-LAUNCH-001", "GPU kernel must return void", token_.offset);
        if (!accept("{"))
            gpu_launch_parse_error("GPU-LAUNCH-001", "GPU kernel requires braced body", token_.offset);
        std::vector<gpu::body_hir::Token> body_tokens;
        std::size_t depth = 1;
        std::size_t count = 0;
        while (depth > 0) {
            if (token_.kind == Kind::End)
                gpu_launch_parse_error("GPU-LAUNCH-001", "unterminated GPU kernel body", token_.offset);
            if (++count > 16384 || depth > 64)
                gpu_launch_parse_error("GPU-LAUNCH-001", "GPU kernel body token/depth budget", token_.offset);
            // GPU device subset excludes strings/templates; their contents
            // are not structural braces and cannot bypass the body envelope.
            if (token_.kind == Kind::String || token_.kind == Kind::Template || token_.kind == Kind::PipeString)
                gpu_launch_parse_error("GPU-LAUNCH-006",
                    "string/template is not a GPU device value", token_.offset);
            if (token_.kind == Kind::Identifier &&
                    (token_.text == "await" || token_.text == "spawn" ||
                     token_.text == "critical" || token_.text == "suspends" ||
                     token_.text == "yield" || token_.text == "actor" ||
                     token_.text == "new" || token_.text == "defer" ||
                     token_.text == "recover" || token_.text == "select" ||
                     token_.text == "readch" || token_.text == "writech" ||
                     token_.text == "throw" || token_.text == "raise" ||
                     token_.text == "panic" || token_.text == "async" ||
                     token_.text == "nb" || token_.text == "using" ||
                     token_.text == "console" || token_.text == "sleep"))
                gpu_launch_parse_error("GPU-LAUNCH-006", "effectful operation in GPU kernel source", token_.offset);
            if (token_.kind == Kind::Symbol && token_.text == "{") ++depth;
            else if (token_.kind == Kind::Symbol && token_.text == "}") --depth;
            if (depth > 0) {
                const auto kind = token_.kind == Kind::Integer
                    ? gpu::body_hir::TokenKind::Integer
                    : token_.kind == Kind::Identifier
                        ? gpu::body_hir::TokenKind::Identifier
                        : gpu::body_hir::TokenKind::Symbol;
                body_tokens.push_back({kind, std::string(token_.text)});
            }
            advance();
        }
        try {
            sig = gpu::source_link::checked_signature(std::move(sig));
            for (const auto& existing : gpu_kernel_source_signatures_)
                if (existing.symbol == sig.symbol)
                    gpu_launch_parse_error("GPU-LAUNCH-001",
                        "duplicate GPU source kernel declaration", token_.offset);

            std::vector<gpu::body_hir::Parameter> body_params;
            body_params.reserve(sig.parameters.size());
            for (const auto& p : sig.parameters) {
                gpu::body_hir::Type type;
                switch (p.type) {
                    case gpu::typed_ir::Parameter::F32: type = gpu::body_hir::Type::F32; break;
                    case gpu::typed_ir::Parameter::I64: type = gpu::body_hir::Type::I64; break;
                    case gpu::typed_ir::Parameter::U64: type = gpu::body_hir::Type::U64; break;
                    case gpu::typed_ir::Parameter::ReadF32: type = gpu::body_hir::Type::ReadF32; break;
                    case gpu::typed_ir::Parameter::WriteF32: type = gpu::body_hir::Type::WriteF32; break;
                    default:
                        gpu_launch_parse_error("GPU-LAUNCH-002", "unknown GPU body type", token_.offset);
                }
                body_params.push_back({p.name, type});
            }
            auto typed_body = gpu::body_hir::check(body_params, body_tokens);
            if (typed_body.executable() || typed_body.device_code_available() ||
                    typed_body.provider_loans_verified())
                gpu_launch_parse_error("GPU-LAUNCH-008",
                    "forged GPU typed-body execution authority", token_.offset);
            // Validate the restricted source-to-preview lowering against the
            // same lexer tokens, without retaining duplicate source or granting
            // any executable authority. Full GPU declarations still fail closed.
            if (typed_body.guard != gpu::body_hir::Guard::NoOp) {
                const auto preview = gpu::opencl_source::emit_saxpy(body_params, body_tokens);
                if (preview.compiler_device_binary() || preview.executable() ||
                        preview.authenticated_device())
                    gpu_launch_parse_error("GPU-LAUNCH-008",
                        "forged OpenCL preview runtime authority", token_.offset);
            }
            gpu_kernel_typed_body_hirs_.push_back({sig.symbol, std::move(typed_body)});
        } catch (const std::invalid_argument& malformed) {
            throw std::runtime_error(std::string(malformed.what()) +
                    "; no implicit CPU fallback at byte " + std::to_string(token_.offset));
        }
        gpu_kernel_source_signatures_.push_back(std::move(sig));
    }

    gpu::source_mir::Candidate gpu_launch_source_candidate() {
        advance();  // contextual launch; launch(...) remains a normal function call
        auto kernel = gpu_launch_symbol("GPU-LAUNCH-001", "expected statically named kernel");
        if (!accept("(")) gpu_launch_parse_error("GPU-LAUNCH-001", "expected kernel argument list", token_.offset);
        std::vector<std::string> args;
        if (!accept(")")) {
            do {
                if (args.size() >= 64)
                    gpu_launch_parse_error("GPU-LAUNCH-002", "too many kernel arguments", token_.offset);
                if (token_.kind != Kind::Identifier || reserved(token_.text))
                    gpu_launch_parse_error("GPU-LAUNCH-002", "kernel arg needs a bound symbol", token_.offset);
                args.push_back(std::string(token_.text));
                advance();
            } while (accept(","));
            if (!accept(")")) gpu_launch_parse_error("GPU-LAUNCH-002", "invalid kernel argument", token_.offset);
        }
        if (!accept("on") || !accept("gpu") || !accept("("))
            gpu_launch_parse_error("GPU-LAUNCH-004", "explicit GPU placement required", token_.offset);
        auto device = gpu_launch_symbol("GPU-LAUNCH-004", "expected device symbol");
        if (!accept(")") || !accept("{"))
            gpu_launch_parse_error("GPU-LAUNCH-004", "invalid device placement/config", token_.offset);
        const bool logical = token_.text == "over";
        if (!accept(logical ? "over" : "grid") || !accept(":"))
            gpu_launch_parse_error("GPU-LAUNCH-003", "expected grid or over", token_.offset);
        auto extent = gpu_launch_axes(logical);
        if (!accept(",") || !accept(logical ? "group" : "block") || !accept(":"))
            gpu_launch_parse_error("GPU-LAUNCH-003", "expected block/group", token_.offset);
        auto group = gpu_launch_axes(logical);
        if (!accept(",") || !accept("queue") || !accept(":"))
            gpu_launch_parse_error("GPU-LAUNCH-003", "expected queue", token_.offset);
        auto queue = gpu_launch_symbol("GPU-LAUNCH-004", "expected queue symbol");
        auto shared = gpu::source_mir::I64::constant(0);
        if (accept(",")) {
            if (!accept("shared_bytes") || !accept(":"))
                gpu_launch_parse_error("GPU-LAUNCH-003", "unknown launch field", token_.offset);
            shared = gpu_launch_i64();
        }
        if (!accept("}")) gpu_launch_parse_error("GPU-LAUNCH-003", "unexpected launch fields", token_.offset);
        return gpu::source_mir::source_candidate({std::move(kernel), std::move(args),
            std::move(device), std::move(queue),
            {logical ? gpu::source_mir::Mode::LogicalOverGroup :
                gpu::source_mir::Mode::PhysicalGridBlock,
                std::move(extent), std::move(group)}, std::move(shared)});
    }

    // Bounded closed nullary immediate-call profile, not a storable closure.
    // Lexically screen the body before normal expression parsing: this excludes
    // even names which the surrounding parser could fold to scalar literals.
    void check_closed_nullary_body(bool block) {
        Lexer probe = lexer_;
        Token t = token_;
        std::size_t depth = 0;
        for (std::size_t count = 0; count < 256; ++count) {
            if (!block && depth == 0 && count != 0 &&
                t.kind == Kind::Identifier && t.text == "as") return;
            if (t.kind == Kind::Symbol) {
                if (t.text == "(") {
                    if (++depth > 32) break;
                } else if (t.text == ")") {
                    if (depth == 0) {
                        if (!block && count != 0) return;
                        break;
                    }
                    --depth;
                } else if (t.text == ";" && block && depth == 0 && count != 0) {
                    return;
                } else if (t.text != "+" && t.text != "-" && t.text != "*") {
                    break;
                }
            } else if (t.kind != Kind::Integer) {
                break;
            }
            t = probe.next();
        }
        fail("NATIVE_CLOSED_LAMBDA_PROFILE: bounded closed integer arithmetic required");
    }

    std::unique_ptr<Expression> closed_nullary_call() {
        const auto offset = token_.offset;
        const auto take = [&](Kind kind, std::string_view spelling) {
            if (token_.kind != kind || token_.text != spelling) return false;
            advance();
            return true;
        };
        const auto need = [&](Kind kind, std::string_view spelling) {
            if (!take(kind, spelling))
                fail("NATIVE_CLOSED_LAMBDA_PROFILE: expected " + std::string(spelling));
        };
        const auto sym = [&](std::string_view spelling) { return take(Kind::Symbol, spelling); };
        const auto req = [&](std::string_view spelling) { need(Kind::Symbol, spelling); };
        const auto word = [&](std::string_view spelling) { need(Kind::Identifier, spelling); };
        req("(");
        const bool pipes = sym("||");
        bool annotated = false;
        // After a complete nullary pipe head, only (: int) and (=> int)
        // are grouped result clauses. The restricted profile admits int only.
        // A selected malformed clause fails closed; it cannot become a body.
        if (pipes && token_.kind == Kind::Symbol &&
                (token_.text == ":" || token_.text == "=" || token_.text == "(")) {
            const bool grouped = sym("(");
            if (!sym(":")) {
                const auto equal = token_.offset;
                req("=");
                if (token_.offset != equal + 1)
                    fail("NATIVE_CLOSED_LAMBDA_PROFILE: contiguous fat arrow required");
                req(">");
            }
            word("int");
            if (grouped) req(")");
            req("->");
            annotated = true;
        } else if (!pipes || token_.kind != Kind::Symbol || token_.text != "{") {
            req("->");
        }
        if (!annotated && sym("<")) {
            word("int"); req(">"); annotated = true;
        }
        // Parenthesized annotation only when followed by an unambiguous
        // admitted operand or block. Ordinary arithmetic grouping stays a body.
        if (!annotated && token_.kind == Kind::Symbol && token_.text == "(") {
            Lexer probe = lexer_;
            const auto type = probe.next();
            const auto close = probe.next();
            const auto body = probe.next();
            if (type.kind == Kind::Identifier && type.text == "int" &&
                close.kind == Kind::Symbol && close.text == ")" &&
                body.offset > close.offset &&
                source_.substr(close.offset + 1, body.offset - close.offset - 1)
                    .find_first_of("\r\n") == std::string_view::npos &&
                (body.kind == Kind::Integer ||
                 (body.kind == Kind::Symbol && body.text == "{"))) {
                req("("); word("int"); req(")");
                annotated = true;
            }
        }
        if (!annotated && token_.kind == Kind::Identifier && token_.text == "int" &&
                peek_next().kind == Kind::Symbol && peek_next().text == "{") {
            advance();
            annotated = true;
        }
        const bool block = sym("{");
        if (block) word("return");
        check_closed_nullary_body(block);
        Function helper;
        helper.offset = offset;
        helper.native_internal = true;
        helper.return_type = ScalarType::I64;
        // The preflight admits only literal additive/multiplicative arithmetic.
        // Stop at the whole-body boundary, before the general cast parser.
        helper.result = additive();
        const std::unordered_set<std::string> no_captures;
        if (!tuple_pattern_scalar(*helper.result, &no_captures))
            fail("NATIVE_CLOSED_LAMBDA_PROFILE: non-integer or captured body");
        if (block) { req(";"); req("}"); }
        if (take(Kind::Identifier, "as")) {
            if (annotated) fail("NATIVE_CLOSED_LAMBDA_PROFILE: duplicate result annotation");
            req("<"); word("int"); req(">");
        }
        req(")");
        if (!sym("(") || !sym(")"))
            fail("NATIVE_CLOSED_LAMBDA_PROFILE: immediate call with zero arguments required");
        if (closed_nullary_helpers_.size() >= 128)
            fail("NATIVE_CLOSED_LAMBDA_PROFILE: maximum 128 helpers");
        helper.name = "$atto_closed_nullary$" + std::to_string(closed_nullary_helpers_.size());
        auto call = make_expression(Expression::Kind::Call, offset);
        call->name = helper.name;
        closed_nullary_helpers_.push_back(std::move(helper));
        return call;
    }

    // A bounded, independent body parser deliberately does not consult
    // surrounding aggregate folding, local bindings, or method receivers.
    // The normal typed Function/Call and checked arithmetic backend remain
    // authoritative. This is an immediate positional call, not a closure.
    std::unique_ptr<Expression> closed_typed_scalar_body(
            const std::unordered_set<std::string>& bindings,
            std::size_t& budget, unsigned depth = 0, unsigned precedence = 0) {
        using K = Expression::Kind;
        if (depth > 32 || budget == 0)
            fail("NATIVE_TYPED_LAMBDA_PROFILE: body limit");
        --budget;
        const auto offset = token_.offset;
        const auto sym = [&](std::string_view spelling) {
            return token_.kind == Kind::Symbol && token_.text == spelling;
        };
        std::unique_ptr<Expression> left;
        if (sym("-")) {
            advance();
            left = make_expression(K::Negate, offset);
            left->left = closed_typed_scalar_body(bindings, budget, depth + 1, 3);
        } else if (sym("(")) {
            advance();
            left = closed_typed_scalar_body(bindings, budget, depth + 1);
            if (!sym(")")) fail("NATIVE_TYPED_LAMBDA_PROFILE: expected grouped operand close");
            advance();
        } else if (token_.kind == Kind::Integer) {
            left = make_expression(K::Integer, offset);
            left->integer = integer_literal();
        } else if (token_.kind == Kind::Identifier &&
                   bindings.count(std::string(token_.text))) {
            left = make_expression(K::Variable, offset);
            left->name = std::string(token_.text);
            advance();
        } else {
            fail("NATIVE_TYPED_LAMBDA_PROFILE: expected integer or bound parameter");
        }
        for (;;) {
            const unsigned binding = sym("*") ? 2u : (sym("+") || sym("-")) ? 1u : 0u;
            if (binding == 0 || binding < precedence) return left;
            if (budget == 0) fail("NATIVE_TYPED_LAMBDA_PROFILE: body limit");
            --budget;
            const auto kind = sym("*") ? K::Multiply : sym("+") ? K::Add : K::Subtract;
            const auto op_offset = token_.offset;
            advance();
            auto op = make_expression(kind, op_offset);
            op->left = std::move(left);
            op->right = closed_typed_scalar_body(bindings, budget, depth + 1, binding + 1);
            left = std::move(op);
        }
    }

    std::unique_ptr<Expression> closed_typed_scalar_call() {
        const auto offset = token_.offset;
        const auto sym = [&](std::string_view spelling) {
            if (token_.kind != Kind::Symbol || token_.text != spelling) return false;
            advance(); return true;
        };
        const auto req = [&](std::string_view spelling) {
            if (!sym(spelling))
                fail("NATIVE_TYPED_LAMBDA_PROFILE: expected " + std::string(spelling));
        };
        const auto word = [&](std::string_view spelling) {
            if (token_.kind != Kind::Identifier || token_.text != spelling)
                fail("NATIVE_TYPED_LAMBDA_PROFILE: expected " + std::string(spelling));
            advance();
        };
        req("(");
        // Leading result annotations are explicit signature syntax, not
        // conversions. This immediate-call profile admits only i64.
        bool leading_result = false;
        if (sym("<")) {
            word("int"); req(">"); leading_result = true;
        } else if (token_.kind == Kind::Identifier &&
                   peek_next().kind == Kind::Symbol && peek_next().text == "•") {
            word("int"); req("•"); leading_result = true;
        }
        const bool empty_head = leading_result && sym("||");
        if (!empty_head) req("|");
        Function helper;
        helper.offset = offset;
        helper.native_internal = true;
        helper.return_type = ScalarType::I64;
        std::unordered_set<std::string> bindings;
        if (!empty_head) {
        do {
            if (helper.parameters.size() >= 8)
                fail("NATIVE_TYPED_LAMBDA_PROFILE: maximum 8 parameters");
            std::string name;
            if (token_.kind == Kind::Identifier && token_.text == "int") {
                word("int"); name = identifier();
            } else {
                name = identifier(); req(":"); word("int");
            }
            if (name == "_" || name == "self" || name == "arguments" ||
                !bindings.insert(name).second)
                fail("NATIVE_TYPED_LAMBDA_PROFILE: invalid or duplicate parameter");
            Parameter param;
            param.name = std::move(name);
            param.scalar_type = ScalarType::I64;
            helper.parameters.push_back(std::move(param));
        } while (sym(","));
        req("|");
        }
        if (sym(":")) {
            if (leading_result)
                fail("NATIVE_TYPED_LAMBDA_PROFILE: duplicate result annotation");
            word("int");
        }
        req("->");
        const bool block = sym("{");
        if (block) word("return");
        std::size_t budget = 64;
        helper.result = closed_typed_scalar_body(bindings, budget);
        if (block) { req(";"); req("}"); }
        req(")"); req("(");
        auto call = make_expression(Expression::Kind::Call, offset);
        // Narrow first slice: literal positional arguments only. This avoids
        // introducing capture or argument side effects under the new syntax.
        for (std::size_t i = 0; i < helper.parameters.size(); ++i) {
            if (i) req(",");
            const auto arg_offset = token_.offset;
            if (token_.kind != Kind::Integer &&
                !(token_.kind == Kind::Symbol && token_.text == "-"))
                fail("NATIVE_TYPED_LAMBDA_PROFILE: signed integer literal argument required");
            auto value = make_expression(Expression::Kind::Integer, arg_offset);
            value->integer = signed_integer_literal();
            call->arguments.push_back(std::move(value));
        }
        req(")");
        if (closed_nullary_helpers_.size() >= 128)
            fail("NATIVE_TYPED_LAMBDA_PROFILE: maximum 128 helpers");
        helper.name = "$atto_closed_typed$" + std::to_string(closed_nullary_helpers_.size());
        call->name = helper.name;
        call->argument_names.resize(call->arguments.size());
        closed_nullary_helpers_.push_back(std::move(helper));
        return call;
    }

    std::unique_ptr<Expression> primary() {
        const auto offset = token_.offset;
        if (token_.kind == Kind::Symbol && token_.text == "(") {
            const auto next = peek_next();
            if (next.kind == Kind::Symbol && (next.text == "->" || next.text == "||"))
                return closed_nullary_call();
            if (next.kind == Kind::Symbol && (next.text == "|" || next.text == "<"))
                return closed_typed_scalar_call();
            if (next.kind == Kind::Identifier) {
                Lexer probe = lexer_;
                (void)probe.next(); // first token following '('
                const auto separator = probe.next();
                if (separator.kind == Kind::Symbol && separator.text == "•")
                    return closed_typed_scalar_call();
            }
        }
        // Literal payload text is data, never a keyword or lambda token.
        // Keep real template interpolation parsing in template_literal().
        if (token_.kind == Kind::String) {
            auto expr = make_expression(Expression::Kind::String, offset);
            expr->name = string_literal(token_.text);
            advance();
            return expr;
        }
        if (token_.kind == Kind::PipeString) {
            const auto raw = token_.text;
            advance();
            return pipe_template_literal(raw, offset);
        }
        if (token_.kind == Kind::Template) {
            const std::string_view raw = token_.text;
            advance();
            return template_literal(raw, offset);
        }
        if (token_.kind == Kind::Identifier &&
                named_aggregate_locals_.count(std::string(token_.text)))
            return named_aggregate_projection();
        if (token_.kind == Kind::Identifier) {
            const auto binding = named_aggregate_scalars_.find(std::string(token_.text));
            if (binding != named_aggregate_scalars_.end()) {
                const auto& field = binding->second;
                if (field.is_bool) {
                    // Use the same token-independent boolean expression as
                    // the ordinary literal path (checked below).
                    auto result = make_expression(Expression::Kind::Boolean, offset);
                    result->boolean = field.value != 0;
                    advance();
                    return result;
                }
                auto result = make_expression(Expression::Kind::Integer, offset);
                result->integer = field.value;
                advance();
                return result;
            }
        }
        // Distinguish the contextual function name loop(...) from loop(val ...).
        if (token_.text == "loop") {
            Lexer look = lexer_;
            if (look.next().text == "(" && look.next().text == "val") {
                auto plan = make_expression(Expression::Kind::ClosedRecur, offset);
                advance(); require("(");
                do {
                    if (plan->recur_names.size() >= 8) fail("E_RECUR_LIMIT: state bindings");
                    require("val");
                    auto name = identifier();
                    if (name == "recur" || name == "loop" ||
                        std::find(plan->recur_names.begin(), plan->recur_names.end(), name) != plan->recur_names.end())
                        fail("E_RECUR_BINDING: duplicate or reserved state");
                    if (accept(":")) require("int");
                    require("=");
                    plan->recur_names.push_back(std::move(name));
                    plan->recur_initializers.push_back(expression());
                } while (accept(","));
                require(")"); require("{");
                bool terminal_else = false;
                while (accept("if")) {
                    if (plan->recur_predicates.size() >= 32) fail("E_RECUR_LIMIT: exit guards");
                    plan->recur_predicates.push_back(expression());
                    require("{"); require("break");
                    plan->recur_results.push_back(expression());
                    require(";"); require("}");
                    if (accept("else")) { require("{"); terminal_else = true; break; }
                }
                require("recur"); require("(");
                do {
                    if (plan->recur_updates.size() >= 8) fail("E_RECUR_LIMIT: updates");
                    plan->recur_updates.push_back(expression());
                } while (accept(","));
                require(")"); require(";");
                if (terminal_else) { require("}"); accept("fi"); }
                require("}");
                if (token_.text == "(" || !valid_closed_recur(*plan))
                    fail("E_VALUE_LOOP_PROFILE: invalid closed i64 recur expression");
                return plan;
            }
        }

        // A closed, single-valued-break loop has no observable backedge.
        // Keep the normal typed expression and native codegen paths in
        // authority; reject bare names/calls and general loop CFGs.
        if (token_.text == "loop" && peek_next().text == "{") {
            advance();
            require("{");
            require("break");
            if (token_.text == ";" || token_.text == "}")
                fail("E_BREAK_VALUE: value loop requires a break operand");
            auto value = expression();
            using K = Expression::Kind;
            switch (value->kind) {
                case K::Integer: case K::Boolean: case K::String:
                case K::Negate: case K::Abs: case K::LogicalNot:
                case K::Add: case K::Subtract: case K::Multiply:
                case K::Remainder: case K::Modulo: case K::BitAnd: case K::BitOr: case K::BitXor:
                case K::Equal: case K::NotEqual: case K::Less:
                case K::LessEqual: case K::Greater: case K::GreaterEqual:
                case K::LogicalAnd: case K::LogicalOr: case K::LogicalXor:
                case K::Conditional: case K::Cast:
                case K::ShiftLeft: case K::ShiftRight: case K::ShiftUnsignedRight:
                    break;
                default:
                    fail("value-loop operand requires typed CFG lowering");
            }
            require(";");
            require("}");
            if (token_.text == "(")
                fail("calling a computed value loop");
            return value;
        }

        // Source-to-MIR analysis runs inside the real compiler parser, but
        // never publishes an executable AST or LLVM scalar fallback.
        if (token_.text == "launch" &&
                peek_next().kind == Kind::Identifier) {
            try {
                const auto candidate = gpu_launch_source_candidate();
                if (candidate.executable() || candidate.type_checked())
                    gpu_launch_parse_error("GPU-LAUNCH-008", "forged source execution authority", offset);
                // A declaration seen earlier in this compilation unit yields a
                // checked typed *signature shape* and arity, never host values
                // or an executable GPU token. Legacy launch-only negative
                // fixture syntax stays at source-shape admission until G1d.
                if (!gpu_kernel_source_signatures_.empty()) {
                    const auto linked = gpu::source_link::link(
                        gpu_kernel_source_signatures_, candidate);
                    if (linked.executable() || linked.host_arguments_typed() ||
                            linked.kernel_body_verified())
                        gpu_launch_parse_error("GPU-LAUNCH-008",
                            "forged GPU source-link authority", offset);
                }
            } catch (const std::invalid_argument& malformed) {
                throw std::runtime_error(std::string(malformed.what()) +
                        "; no implicit CPU fallback at byte " + std::to_string(offset));
            }
            throw std::runtime_error(
                    "GPU-LAUNCH-008: source MIR created, but typed kernel ABI, "
                    "owned device loans, completion fence and physical GPU "
                    "lowering are absent; no implicit CPU fallback at byte " +
                    std::to_string(offset));
        }

        // FAT_ARROW annotates the inline lambda's result type, but native
        // closure frames and typed capture ownership are not lowered yet.
        // Fail specifically here rather than allowing a logical-or token to
        // masquerade as a value at the beginning of an expression.
        if (token_.text == "|")
            fail("NATIVE_INLINE_LAMBDA_UNSUPPORTED: only closed scalar unary tuple-pattern pipelines are admitted");
        if (token_.text == "||") {
            // The native lexer deliberately does not yet combine => into
            // a single token; matching it as a lookahead symbol would miss
            // every typed inline lambda. A leading || cannot be a valid
            // binary logical-or expression, so reject it unconditionally.
            fail("NATIVE_LAMBDA_CLOSURE_UNSUPPORTED: => Type -> lambda requires "
                 "native closure and ownership lowering");
        }

        // nb is a nonblocking channel/select modifier. It is never permission
        // for suspension inside an otherwise synchronous match/switch.
        if (token_.text == "nb") {
            const std::string next(peek_next().text);
            if (next == "match" || next == "switch")
                throw std::runtime_error(
                    "native nb match/switch is invalid: nb applies to channel/select operations, not dispatch arms at byte " +
                    std::to_string(token_.offset));
        }
        if (token_.text == "match") return value_match_expression();
        if (token_.text == "switch") return value_switch_expression();
        if (token_.text == "do") {
            const std::string next(peek_next().text);
            if (next == "match" || next == "switch")
                throw std::runtime_error(
                    "procedural do match/switch is a statement, not a value expression at byte " +
                    std::to_string(token_.offset));
        }
        if (accept("new")) {
            auto expr = make_expression(Expression::Kind::RecordConstruct, offset);
            expr->name = type_identifier();
            require("(");
            if (!accept(")")) {
                do expr->arguments.push_back(expression()); while (accept(","));
                require(")");
            }
            return expr;
        }
        if ((token_.text == "stdio" || token_.text == "process") &&
                peek_next().text == ".") {
            const std::string receiver(token_.text);
            if (module_names_.count(receiver) || function_import_names_.count(receiver))
                fail("E_STDOUT_SHADOW: native stdout requires an unshadowed endpoint");
            advance();
            require(".");
            auto expr = make_expression(Expression::Kind::Console, offset);
            expr->console_receiver = receiver;
            // String unless the native type checker proves an int/bool argument.
            expr->resolved_type = ScalarType::String;
            expr->name = identifier();
            using Target = Expression::ConsoleTarget;
            const bool diagnostic =
                (receiver == "stdio" && (expr->name == "err" || expr->name == "meta")) ||
                (receiver == "process" && (expr->name == "stderr" || expr->name == "stdmeta"));
            if (diagnostic) {
                expr->console_target = (expr->name == "meta" || expr->name == "stdmeta") ? Target::Metadata : Target::Stderr;
                require(".");
                const std::string member = identifier();
                if (member != "write" && member != "write_line")
                    fail("E_STDIO: unsupported native diagnostic endpoint operation");
                require("(");
                expr->left = expression();
                require(")");
                const std::size_t newline = member == "write_line" ? 1 : 0;
                if (expr->left->kind != Expression::Kind::String)
                    fail("E_STDIO_LITERAL: native diagnostic output requires a closed string literal");
                if (expr->left->name.size() > 65536 - newline)
                    fail("E_STDOUT_RECORD_LIMIT: native diagnostic record exceeds 65536 bytes");
                expr->name = newline ? "println" : "print";
                return expr;
            }
            if ((receiver == "stdio" && (expr->name == "out" || expr->name == "stdout")) ||
                    (receiver == "process" && expr->name == "stdout")) {
                // Canonical stdout aliases share existing native Console lowering.
                // Retain stdio.stdout only for old fixture compatibility.
                const std::string endpoint = receiver + "." + expr->name;
                require(".");
                const std::string member = identifier();
                if (member == "write") expr->name = "print";
                else if (member == "write_line" || (member == "println" && endpoint == "stdio.stdout")) expr->name = "println";
                else fail("unsupported native " + endpoint + " operation");
                require("(");
                expr->left = expression();
                if (token_.text == ",") fail(endpoint + "." + member + " takes exactly one argument");
                require(")");
                return expr;
            }
            if (receiver != "stdio" || (expr->name != "print" && expr->name != "println" && expr->name != "log"))
                fail("unsupported native stdio operation");
            require("(");
            std::vector<std::unique_ptr<Expression>> values;
            if (!accept(")")) {
                do {
                    if (values.size() == 32) fail("native stdio argument count exceeds 32");
                    values.push_back(expression());
                } while (accept(","));
                require(")");
            }
            // Existing one-value print/println retains ordinary typed lowering.
            if (values.size() == 1 && expr->name != "log") {
                expr->left = std::move(values.front());
                return expr;
            }
            // Fold only closed scalar literals. No guest evaluation is erased.
            // Newline is part of the immutable record, not a separate host call.
            const bool spaced = expr->name == "log";
            const bool newline = expr->name != "print";
            std::string record;
            constexpr std::size_t max_bytes = 65536;
            auto append = [&](std::string_view part) {
                if (part.size() > max_bytes - record.size())
                    fail("E_STDOUT_RECORD_LIMIT: native static stdio exceeds 65536 bytes");
                record.append(part);
            };
            bool literals = true;
            for (std::size_t i = 0; i < values.size(); ++i) {
                const auto& v = *values[i];
                std::string text;
                if (v.kind == Expression::Kind::String) text = v.name;
                else if (v.kind == Expression::Kind::Integer) text = std::to_string(v.integer);
                else if (v.kind == Expression::Kind::Boolean) text = v.boolean ? "true" : "false";
                else if (v.kind == Expression::Kind::Negate && v.left &&
                         v.left->kind == Expression::Kind::Integer &&
                         v.left->integer >= 0)
                    text = std::to_string(-v.left->integer);
                else { literals = false; break; }
                if (spaced && i != 0) append(" ");
                append(text);
            }
            if (literals) {
                if (newline) append("\n");
                expr->left = make_expression(Expression::Kind::String, offset);
                expr->left->name = std::move(record);
                expr->name = "print";
                return expr;
            }
            // Dynamic display is not arithmetic/string addition. Retain the
            // original operand order for independent scalar and ownership checks.
            expr->left = std::move(values.front());
            for (std::size_t i = 1; i < values.size(); ++i)
                expr->arguments.push_back(std::move(values[i]));
            return expr;
        }
        if (accept("(")) {
            // Java/Graal's () is a zero-slot Tuple, not grouping.
            // Native scalar lowering must reject all tuple arities before IR.
            if (token_.text == ")") {
                fail("native tuple literal unsupported: fixed product layout and ownership lowering are not implemented");
            }
            auto inner = expression();
            if (token_.text == ",") {
                fail("native tuple literal unsupported: fixed product layout and ownership lowering are not implemented");
            }
            require(")");
            return inner;
        }
        if (token_.kind == Kind::Integer) {
            auto expr = make_expression(Expression::Kind::Integer, offset);
            expr->integer = integer_literal();
            return expr;
        }
        // Java/Graal owns the full tuple/Entry product model today. The
        // constrained native frontend must reject those value forms explicitly
        // rather than misparse them as scalar variables/array calls and emit
        // partial or ABI-incompatible IR. An ordinary user function named
        // tuple(...) remains legal because only the explicit tuple { ... }
        // spelling is recognized here.
        if (token_.text == "tuple") {
            Lexer lookahead = lexer_;
            if (lookahead.next().text == "{") {
                fail("native tuple literal unsupported: fixed product layout and ownership lowering are not implemented");
            }
        }
        if (token_.text == "Entry") {
            Lexer lookahead = lexer_;
            const Token next = lookahead.next();
            // This constrained native expression grammar interprets '<'
            // after an identifier as generic call type arguments, not as
            // relational comparison. Reject Entry product syntax before it
            // can be treated as an ordinary scalar generic call.
            // A local scalar named Entry remains legal without this suffix.
            if (next.text == "." || next.text == "<") {
                fail("native Entry<K,V> unsupported: nominal key/value product layout and ownership lowering are not implemented");
            }
        }

        if (token_.text == "true" || token_.text == "false") {
            auto expr = make_expression(Expression::Kind::Boolean, offset);
            expr->boolean = token_.text == "true";
            advance();
            return expr;
        }
        // Explicit brace tuples and nominal Entry values have no LLVM native
        // product ABI. Do not lower them as scalars, and do not steal ordinary
        // calls to a user function named tuple(...).
        if (token_.text == "tuple") {
            Lexer lookahead = lexer_;
            if (lookahead.next().text == "{") {
                fail("native tuple literal unsupported: fixed product layout and ownership lowering are not implemented");
            }
        }
        if (token_.text == "Entry") {
            Lexer lookahead = lexer_;
            const Token next = lookahead.next();
            // '<' in native expressions is currently parsed as generic-call
            // syntax, so Entry<...> must fail before scalar lowering.
            if (next.text == "." || next.text == "<") {
                fail("native Entry<K,V> unsupported: nominal key/value product layout and ownership lowering are not implemented");
            }
        }
        // AttoLang std.thread is not yet a scalar function or class call.
        // Until the compiler owns typed ThreadSpawn IR, immutable Send/Sync
        // proofs, isolate-generation authority and asynchronous scheduler
        // join lowering, reject the source call before ordinary expression
        // lowering. Preserve ordinary functions named thread()/std().
        if (token_.text == "thread" || token_.text == "std") {
            Lexer lookahead = lexer_;
            const auto first = lookahead.next();
            bool thread_namespace = token_.text == "thread";
            if (!thread_namespace && first.text == ".") {
                thread_namespace = lookahead.next().text == "thread";
            }
            if (thread_namespace) {
                const auto dot = token_.text == "thread"
                    ? first : lookahead.next();
                const auto member = lookahead.next();
                // Even an uninvoked thread.spawn member would be an
                // unverified first-class thread capability. Never let it
                // flow through ordinary scalar/record lowering.
                if (dot.text == "." && member.text == "spawn") {
                    fail("THREAD_SPAWN_BACKEND_UNSUPPORTED: AttoLang std.thread "
                         "requires compiler-owned Send/Sync capture proofs, "
                         "isolate-scoped native admission and asynchronous "
                         "scheduler join lowering");
                }
            }
        }
        // 'task' is contextual in Oreslang v2. Preserve ordinary identifiers
        // named task, but fail closed when it opens a task block.
        if (token_.text == "task") {
            Lexer lookahead = lexer_;
            if (lookahead.next().text == "{")
                fail("native execution task lowering unsupported: scheduler-owned Task/Future continuation required; no implicit inline execution");
        }
        // Native scalar Math operations are compiler intrinsics, not host-lib
        // calls. Keep them single-evaluation and checked at the i64 boundary.
        if (token_.text == "Math" && peek_next().text == "." && module_names_.count("Math") == 0) {
            advance();
            require(".");
            const std::string operation = identifier();
            if (operation != "abs" && operation != "neg")
                fail("unsupported native Math intrinsic '" + operation + "'");
            require("(");
            auto argument = expression();
            if (token_.text != ")")
                fail("native Math intrinsic requires exactly one argument");
            require(")");
            auto intrinsic = make_expression(
                operation == "abs" ? Expression::Kind::Abs : Expression::Kind::Negate,
                offset);
            intrinsic->left = std::move(argument);
            return intrinsic;
        }
        // The recursive factory API is a compiler-recognized actor intrinsic,
        // never an ordinary scalar method or host reflection call. Until
        // checked descriptor, move-only ownership, capacity reservations and
        // transactional start are wired into LLVM IR, reject the actual
        // token sequence before parsing/evaluating nested constructor args.
        // Lexical lookahead skips comments and strings are distinct tokens,
        // so incidental text cannot trigger this source admission guard.
        if (token_.text == "Actor") {
            Lexer lookahead = lexer_;
            const auto separator = lookahead.next().text;
            if (separator == "." || separator == "::") {
                const auto operation = lookahead.next().text;
                if (operation == "pipe" || operation == "connect") {
                    // A generic invocation also requires this intrinsic, not
                    // an ordinary named runtime function. Reject before
                    // parsing/evaluating constructor or ActorRef arguments.
                    const auto invocation = lookahead.next().text;
                    if (invocation == "(" || invocation == "<") {
                        if (operation == "pipe")
                            fail("NESTED_ACTOR_PIPE_LLVM_NOT_IMPLEMENTED: typed "
                                 "actor descriptors, scoped supervision and "
                                 "transactional start require native lowering");
                        fail("ACTOR_CONNECT_LLVM_NOT_IMPLEMENTED: live ActorRef "
                             "ownership, generation and bounded DATA admission "
                             "require native compiler lowering");
                    }
                }
            }
        }

        // Opaque ActorGroup and join permits are runtime-affine capabilities.
        // Never silently admit a native scalar name or emit partial IR.
        if (token_.text == "ActorGroup" ||
            token_.text == "ActorGroupJoinCapability")
            fail("native ActorGroup source lowering unsupported: "
                 "typed membership capabilities and lifecycle authority required");
        if (actor_handler_active_ && token_.text == "self") {
            advance();
            require(".");
            auto field = make_expression(Expression::Kind::Variable, offset);
            field->name = identifier();
            return field;
        }
        // Restricted native core gates. Until resolved intrinsic shadowing is
        // implemented these spellings are reserved, not arbitrary user calls.
        if (token_.kind == Kind::Identifier &&
                (token_.text == "And" || token_.text == "Or" || token_.text == "Xor") &&
                peek_next().text == "(") {
            const auto name = token_.text;
            const auto kind = name == "And" ? Expression::Kind::LogicalAnd :
                name == "Or" ? Expression::Kind::LogicalOr : Expression::Kind::LogicalXor;
            advance();
            require("(");
            const bool pack = accept("[");
            std::vector<std::unique_ptr<Expression>> operands;
            if (!(pack ? token_.text == "]" : token_.text == ")")) {
                do {
                    if (operands.size() >= 32)
                        fail("native Boolean reduction exceeds 32 operands");
                    auto item = expression();
                    // Only effect-free Boolean literals are admitted in this
                    // pack slice; never turn effectful array construction lazy.
                    if (pack && item->kind != Expression::Kind::Boolean)
                        fail("native Boolean array pack requires literal bool elements; general array reduction unsupported");
                    operands.push_back(std::move(item));
                } while (accept(","));
            }
            if (pack) require("]");
            require(")");
            if (!pack && operands.size() < 2)
                fail("native Boolean reduction requires at least two scalar operands");
            if (operands.empty()) {
                auto identity = make_expression(Expression::Kind::Boolean, offset);
                identity->boolean = name == "And";
                return identity;
            }
            auto result = std::move(operands.front());
            for (std::size_t i = 1; i < operands.size(); ++i) {
                auto call = make_expression(kind, offset);
                call->left = std::move(result);
                call->right = std::move(operands[i]);
                result = std::move(call);
            }
            return result;
        }
        // Named integer operations remain available; % is not source arithmetic.
        // A user module named Integer keeps its ordinary qualified calls.
        if (token_.kind == Kind::Identifier && token_.text == "Integer" &&
                peek_next().text == "." && !module_names_.count("Integer")) {
            advance();
            require(".");
            const std::string operation = identifier();
            Expression::Kind kind;
            if (operation == "rem") kind = Expression::Kind::Remainder;
            else if (operation == "mod") kind = Expression::Kind::Modulo;
            else if (operation == "bitXor") kind = Expression::Kind::BitXor;
            else fail("native Integer." + operation + " is unsupported; use Integer.rem, Integer.mod or Integer.bitXor");
            require("(");
            auto call = make_expression(kind, offset);
            call->left = expression();
            require(",");
            call->right = expression();
            require(")");
            return call;
        }
        const bool extension_self = extension_header_active_ && token_.text == "self";
        if (token_.kind != Kind::Identifier || (reserved(token_.text) && token_.text != "pattern" &&
                !sum_variant(token_.text) &&
                !(token_.text == "self" && (!method_scope_.empty() || extension_self)))) {
            fail("expected int expression");
        }
        auto expr = make_expression(Expression::Kind::Variable, offset);
        if (token_.text == "self" && (!method_scope_.empty() || extension_self)) {
            expr->name = "self";
            advance();
        }
        else if (sum_variant(token_.text)) { expr->name = token_.text; advance(); }
        else expr->name = identifier();
        if (module_names_.count(expr->name) && accept(".")) expr->name += "." + identifier();
        if ((expr->name == "lt" || expr->name == "lifetime") && token_.text == "!" &&
                token_.offset == offset + expr->name.size() && peek_next().text == "(")
            fail("E_LIFETIME_CONTEXT: declare lt! a in the signature and use lt=a on borrowed types");
        if (token_.text == "!") return macro_expression(expr->name, offset);
        if (generic_call_type_arguments_ahead()) {
            require("<");
            expr->type_arguments_present = true;
            if (!accept(">")) {
                bool seen_named = false;
                do {
                    GenericTypeArgument argument;
                    if (token_.kind == Kind::Identifier && token_.text != "int") {
                        Lexer lookahead = lexer_;
                        if (lookahead.next().text == "=") {
                            argument.name = identifier();
                            require("=");
                            seen_named = true;
                        }
                    }
                    if (argument.name.empty() && seen_named)
                        fail("positional generic argument after named argument");
                    if (accept("_")) argument.infer = true;
                    else if (accept("int")) argument.type = "int";
                    else if (token_.kind == Kind::Identifier &&
                             scalar_alias_targets_.count(std::string(token_.text))) {
                        std::string alias = identifier();
                        if (resolve_scalar_alias(alias) != ScalarType::I64)
                            fail("native scalar generic type requires int ABI");
                        argument.type = "int";
                    } else fail("native scalar generic type requires int or bare '_' (non-scalar generics unsupported)");
                    expr->type_arguments.push_back(std::move(argument));
                } while (accept(","));
                require(">");
            }
            if (token_.text != "(")
                fail("generic type arguments require a call");
        }
        if (accept("(")) {
            expr->kind = Expression::Kind::Call;
            bool named_seen = false;
            std::unordered_set<std::string> labels;
            if (!accept(")")) {
                do {
                    if (token_.kind == Kind::Symbol && accept(":")) {
                        const std::string label = std::string(token_.text);
                        auto value = parse_named_argument_pun();
                        // Do not compare lexical names before Pair-key resolution.
                        named_seen = true;
                        expr->argument_names.push_back(label);
                        expr->arguments.push_back(std::move(value));
                        continue;
                    }
                    if (named_argument_ahead()) {
                        std::string label = identifier();
                        if (!accept(":")) require("=");
                        if (!labels.insert(label).second) {
                            fail("duplicate named argument '" + label + "'");
                        }
                        named_seen = true;
                        expr->argument_names.push_back(std::move(label));
                    } else {
                        if (named_seen) fail("positional argument cannot follow named argument");
                        expr->argument_names.emplace_back();
                    }
                    expr->arguments.push_back(expression());
                } while (accept(","));
                require(")");
            }
        }
        if (sum_variant(expr->name)) {
            if (expr->type_arguments_present) fail("native sum explicit constructor type arguments unsupported; use a declared sum type");
            const std::size_t arity = expr->name == "None" ? 0 : 1;
            if (expr->arguments.size() != arity || (!expr->argument_names.empty() && std::any_of(expr->argument_names.begin(), expr->argument_names.end(), [](const std::string& s) { return !s.empty(); })))
                fail("native sum constructor requires its exact positional payload arity");
            expr->kind = Expression::Kind::SumConstruct;
        }
        // Class-owned array expressions are intentionally limited to one
        // field selection followed by a native array method or .size.
        while (accept(".")) {
            auto field = make_expression(Expression::Kind::Field, offset);
            field->left = std::move(expr);
            if (native_iterator_projection_ && accept("done"))
                field->name = "done";
            else
                field->name = identifier();
            if (field->left && field->left->kind == Expression::Kind::Variable &&
                    box_receivers_.count(field->left->name)) {
                if (field->left->native_box_read || field->name != "get")
                    fail("ATTO_BOX_MAIN_V1_REJECT: only Box<int>.get() is admitted");
                require("("); require(")");
                field->kind = Expression::Kind::Variable;
                field->name = field->left->name;
                field->native_box_read = true;
                field->left.reset();
                expr = std::move(field);
                continue;
            }
            // Keep ActorRef.send(...) for the outer actor action parser.
            // Eager ArrayCall parsing would erase the send/stop ordering.
            const bool named_class_receiver = field->left
                && field->left->kind == Expression::Kind::Variable
                && class_receivers_.count(field->left->name);
            const bool actor_send = field->name == "send" && !named_class_receiver;
            if (!actor_send && accept("(")) {
                field->kind = Expression::Kind::ArrayCall;
                // Member syntax is also used by extension-call lowering. Do not
                // let it bypass the duplicate/ordering rules of direct calls.
                bool member_named_seen = false;
                std::unordered_set<std::string> member_labels;
                if (!accept(")")) {
                    do {
                        if (token_.kind == Kind::Symbol && accept(":")) {
                            const std::string label = std::string(token_.text);
                            auto value = parse_named_argument_pun();
                            member_named_seen = true;
                            field->argument_names.push_back(label);
                            field->arguments.push_back(std::move(value));
                            continue;
                        }
                        if (named_argument_ahead()) {
                            std::string label = identifier();
                            if (!accept(":")) require("=");
                            if (!member_labels.insert(label).second)
                                fail("duplicate named member argument '" + label + "'");
                            member_named_seen = true;
                            field->argument_names.push_back(std::move(label));
                        } else {
                            if (member_named_seen)
                                fail("positional member argument cannot follow named argument");
                            field->argument_names.emplace_back();
                        }
                        field->arguments.push_back(expression());
                    } while (accept(","));
                    require(")");
                }
            }
            expr = std::move(field);
            if (token_.text == "!") {
                fail("NATIVE_MACRO_EXPANDER_REQUIRED: macro invocation is compile-time syntax; "
                     "native expansion must complete before LLVM IR and runtime fallback is forbidden");
            }
        }
        return expr;
    }

    bool generic_call_type_arguments_ahead() const {
        if (token_.text != "<") return false;
        Lexer probe = lexer_; // already positioned immediately after '<'
        std::size_t budget = 0;
        std::size_t nested = 0;
        // Look ahead through nested type arguments, even though this native
        // scalar compiler deliberately rejects their concrete ABI. Otherwise
        // an unsupported call such as fixed<Array<int>>() can be misparsed as
        // a comparison/shift expression and leak an unrelated diagnostic.
        // Keep this probe bounded; it does not allocate or admit nested types.
        while (++budget <= 64) {
            const Token next = probe.next();
            if (next.kind == Kind::End) return false;
            if (next.text == "<") {
                if (++nested > 16) return false;
                continue;
            }
            if (next.text == ">") {
                if (nested != 0) {
                    --nested;
                    continue;
                }
                return probe.next().text == "(";
            }
            if (next.text == "," || next.text == "=" || next.text == "_" ||
                    next.text == "int" || next.kind == Kind::Identifier)
                continue;
            return false;
        }
        return false;
    }

    std::unique_ptr<Expression> parse_named_argument_pun() {
        if (token_.kind != Kind::Identifier || reserved(token_.text))
            fail("named argument shorthand requires an identifier");
        const Token next = peek_next();
        if (next.kind != Kind::Symbol || (next.text != "," && next.text != ")"))
            fail("named argument shorthand requires a single identifier");
        const std::string name(token_.text);
        auto value = expression();
        if (value->kind != Expression::Kind::Variable || value->name != name)
            fail("named argument shorthand requires a lexical variable");
        value->named_pun = true;
        return value;
    }

    bool named_argument_ahead() const {
        if (token_.kind != Kind::Identifier || reserved(token_.text)) return false;
        Lexer lookahead = lexer_;
        const Token separator = lookahead.next();
        if (separator.text == "=") return true;
        // Pair := has no native scalar argument ABI. Never reinterpret it
        // as a named argument, even if the lexer emits separate tokens.
        return separator.text == ":" && lookahead.next().text != "=";
    }

    void export_declaration(Program& program) {
        const auto at = token_.offset;
        require("export");
        require("pub");
        FileExport entry;
        entry.offset = at;
        if (accept("[")) {
            require("pkg");
            require("]");
            entry.visibility = FileExport::Visibility::Package;
        }
        if (accept("class")) entry.kind = FileExport::Kind::Class;
        else if (accept("fnc")) entry.kind = FileExport::Kind::Fnc;
        entry.name = identifier();
        require(";");
        if (program.exports.size() >= 1024) fail("EXPORT_SOURCE_LIMIT: too many file exports");
        program.exports.push_back(std::move(entry));
    }

    bool at_private_abstract_member() const {
        if (token_.text != "private") return false;
        Lexer lookahead = lexer_;
        return lookahead.next().text == "abstract";
    }

    // Contiguous arrow recognition is limited to declaration/statement
    // boundaries. Comparisons and callable punctuation keep their grammar.
    static bool binding_arrow_pair(const Token& first, const Token& second) {
        return first.text == "<" && second.text == "-" && first.offset + 1 == second.offset;
    }
    bool at_literal_transfer_binding() const {
        if (token_.text != "let") return false;
        Lexer probe = lexer_;
        auto name = probe.next();
        if (name.text == "int" || name.text == "bool") name = probe.next();
        if (name.kind != Kind::Identifier) return false;
        const auto first = probe.next();
        const auto second = probe.next();
        return binding_arrow_pair(first, second);
    }
    bool at_literal_transfer_set() const {
        if (token_.text != "set") return false;
        Lexer probe = lexer_;
        if (probe.next().kind != Kind::Identifier) return false;
        const auto first = probe.next();
        const auto second = probe.next();
        return binding_arrow_pair(first, second);
    }
    void require_binding_arrow() {
        if (!binding_arrow_pair(token_, peek_next()))
            fail("E_OWNERSHIP: expected contiguous binding transfer arrow");
        require("<"); require("-");
    }
    std::unique_ptr<Expression> literal_transfer_rhs() {
        auto rhs = expression();
        if (!rhs || (rhs->kind != Expression::Kind::Integer &&
                     rhs->kind != Expression::Kind::Boolean))
            fail("E_OWNERSHIP: native arrow pilot requires intrinsic int or bool literal");
        return rhs;
    }
    LocalBinding literal_transfer_binding(bool scoped = false) {
        LocalBinding binding;
        binding.offset = token_.offset;
        require("let");
        binding.assignable = true;
        binding.owner_mutable = true;
        if (accept("int")) binding.scalar_type = ScalarType::I64;
        else if (accept("bool")) binding.scalar_type = ScalarType::Bool;
        else binding.inferred_scalar = true;
        binding.name = identifier();
        require_binding_arrow();
        binding.initializer = literal_transfer_rhs();
        require(";");
        // All ordinary local declaration checks remain authoritative.
        if (scoped) {
            // A scoped literal must not mutate the parser's outer nominal
            // receiver tables or shadow an outer tracked class authority.
            if (class_literal_locals_.count(binding.name) || class_receivers_.count(binding.name))
                fail("E_OWNERSHIP: scoped literal transfer shadows tracked class");
        } else {
            class_literal_locals_.erase(binding.name);
        }
        return binding;
    }
    Statement literal_transfer_set() {
        Statement statement;
        statement.offset = token_.offset;
        statement.kind = Statement::Kind::ScalarWrite;
        require("set");
        statement.receiver = identifier();
        require_binding_arrow();
        statement.expression = literal_transfer_rhs();
        require(";");
        return statement;
    }

    bool accept(std::string_view text) {
        if (token_.text != text) return false;
        advance();
        return true;
    }

    // Contextual alias: consume only an unqualified type token, not an identifier
    // in expression position. Ambiguous declarations are checked before IR.
    bool accept_boolean_type() {
        if (accept("bool")) return true;
        if (token_.text != "boolean" || peek_next().text == ".") return false;
        boolean_alias_used_ = true;
        advance();
        return true;
    }

    // Statement arms are `if c do ... fi` or `do if c then ... fi`. A bare
    // statement `if c then ... fi` is the migration spelling: the shared
    // libraries still use it and the Java reference still accepts it.
    // Leave a braced block to the caller.
    bool accept_keyword_if_header() {
        const bool semicolon = accept(";");
        if (accept("do") || accept("then")) return true;
        if (semicolon) require("then");
        return false;
    }

    // Consult a copy of the scanner rather than merging arithmetic tokens.
    // The original scanner position and error offset remain unchanged.
    bool at_unsupported_critical_mode() const {
        if (token_.text != "critical") return false;
        Lexer probe = lexer_;
        const Token dash = probe.next();
        if (dash.text != "-" || dash.offset != token_.offset + token_.text.size())
            return false;
        const Token mode = probe.next();
        return (mode.text == "read" || mode.text == "write")
            && mode.offset == dash.offset + 1;
    }

    // Parse the role only after 'define'. A plain transform-pipe expression
    // must still lex as identifier, minus, identifier.
    bool accept_transform_pipe_modifier() {
        if (token_.text != "transform") return false;
        const auto start = token_.offset;
        advance();
        if (token_.text != "-" || token_.offset != start + 9)
            fail("expected contiguous transform-pipe actor modifier");
        advance();
        if (token_.text != "pipe" || token_.offset != start + 10)
            fail("expected contiguous transform-pipe actor modifier");
        advance();
        return true;
    }

    // Same rule as the Java parser. Every `then` form ends in `fi`. A braced
    // form also ends in `fi` in .ores source, where `fi` may stand in for the
    // last `}`; in .atto source the braces close it.
    void close_brace_arm() {
        if (legacy_source_ && token_.text == "fi") return;
        require("}");
    }
    void close_conditional(bool then_form, std::size_t enclosing_keyword_ifs) {
        if (then_form || legacy_source_) require("fi");
        else if (enclosing_keyword_ifs == 0) accept("fi");
    }

    void require(std::string_view text) {
        // A scalar position that names Entry gets its specific diagnostic.
        if (text == "int" && token_.text == "Entry")
            reject_native_entry_boundary(token_.offset);
        if (!accept(text)) fail("expected '" + std::string(text) + "'");
    }

    // Keep the nominal/void Result boundary fail-closed, but let the
    // existing checked scalar sum parser register supported payload types.
    // Probe without consuming tokens: type_identifier owns the actual parse.
    void reject_unlowered_result_type() {
        if (token_.text != "Result") return;
        Lexer look = lexer_;
        const auto open = look.next(), value = look.next(), comma = look.next(),
                   error = look.next(), close = look.next();
        const auto scalar = [](std::string_view t) {
            return t == "int" || t == "bool" || t == "String" || t == "string";
        };
        if (open.text == "<" && comma.text == "," && close.text == ">" &&
                scalar(value.text) && (scalar(error.text) || error.text == "Error"))
            return;
        require("Result");
        require("<");
        if (!accept("void")) {
            fail("native generic Result<T,E> requires source tagged-value lowering");
        }
        require(",");
        if (!accept("ArrayError")) {
            fail("native Result<void,E> requires nominal ArrayError specialization and tagged lowering");
        }
        require(">");
        fail("native Result<void, ArrayError> requires tagged construction, must-use proof and match lowering");
    }

    // Preserve legacy ': int' while admitting the canonical '-> int'.
    // Only return-type positions use this helper; class fields and named
    // parameter syntax retain their existing ':' grammar.
    void require_return_type_separator() {
        if (!accept(":") && !accept("->"))
            fail("expected return type separator ':' or '->'");
    }

    // Caret is a lexical return statement, never an expression operator.
    // Reuse the checked CFG/cleanup lowering of the return keyword.
    bool accept_return_marker() {
        return accept("return") || accept("^");
    }

    void require_return_marker() {
        if (!accept_return_marker()) fail("expected 'return' or '^'");
    }

    // Canonical callable signatures accept `: T` or `-> T` (same rule as main's
    // arrow_return_type handling for named functions).
    void require_return_separator() {
        if (!accept(":")) require("->");
    }

    void array_element(LocalBinding& binding) {
        if (accept("String") || accept("string")) binding.array_element_type = ScalarType::String;
        else if (!accept("int")) binding.array_record_class = type_identifier();
    }

    std::string type_identifier() {
        reject_unlowered_result_type();
        if (token_.text == "any" || token_.text == "unknown")
            fail("native opaque any/unknown unsupported: dynamic tag, ownership and capability-safe lowering required");
        auto name = identifier();
        if ((name == "Option" || name == "Result") && accept("<")) {
            NativeSumType type; type.kind = name == "Option" ? NativeSumType::Kind::Option : NativeSumType::Kind::Result;
            auto payload = [&]() -> ScalarType {
                if (accept("int")) return ScalarType::I64;
                if (accept("bool")) return ScalarType::Bool;
                if (accept("String") || accept("string")) return ScalarType::String;
                fail("native sum class/compound payload requires ownership and lifetime lowering");
            };
            auto scalar_name = [](ScalarType t) { return t == ScalarType::String ? "String" : t == ScalarType::Bool ? "bool" : "int"; };
            // The host-only ArrayResult contract has a zero-payload Ok,
            // but native source tagged-Result lowering has no void payload
            // or nominal-error destructor/layout contract yet. Reject at
            // the wrapper boundary, not via a generic unexpected keyword.
            if (type.kind == NativeSumType::Kind::Result &&
                    token_.text == "void")
                fail("native Result<void,E> requires tagged zero-payload and nominal error lowering");
            type.value_type = payload(); name += "<" + std::string(scalar_name(type.value_type));
            if (type.kind == NativeSumType::Kind::Result) {
                require(",");
                if (accept("Error")) {
                    // The trap error type (spec ch. 7): a sanitized message slot.
                    type.error_type = ScalarType::String; type.trap_error = true; name += ",Error";
                } else {
                    type.error_type = payload(); name += "," + std::string(scalar_name(type.error_type));
                }
            }
            require(">"); type.name = name + ">";
            if (std::none_of(sum_types_.begin(), sum_types_.end(), [&](const NativeSumType& t) { return t.name == type.name; })) sum_types_.push_back(type);
            return type.name;
        }
        if (module_names_.count(name) && accept(".")) name += "." + identifier();
        return name;
    }

    std::string nominal_declaration_name() {
        // '_' is reserved for wildcard/inference-hole use, never a
        // stable runtime nominal identity or module contract name.
        std::string name = identifier();
        if (name == "boolean") boolean_nominal_seen_ = true;
        if (native_ownership_intrinsic_name(name))
            fail("NATIVE_OWNERSHIP_INTRINSIC_RESERVED: compiler-owned nominal cannot be redefined");
        if (name == "Option" || name == "Result")
            fail("native sum type names are compiler-owned");
        if (types::protected_core_identity(name))
            fail("E_PRELUDE_SPOOF: nominal declaration cannot replace compiler-owned core identity");
        if (name == "pattern") fail("contextual pattern keyword cannot declare a native nominal type");
        if (name == "_") fail("wildcard '_' cannot be declared as a nominal type name");
        return name;
    }

    std::string identifier() {
        // SelectPlan and SelectCase are source-level linear ownership
        // capabilities, never ordinary scalar/class identifiers. Reject
        // their native use explicitly; generic parser errors are not a
        // trustworthy compiler admission boundary.
        if (token_.text == "SelectPlan" || token_.text == "SelectCase")
            fail("native SelectPlan/SelectCase ownership unsupported: "
                 "linear case tickets, cancellation and scheduler lowering required");
        if (token_.text == "ActorGroup" ||
            token_.text == "ActorGroupJoinCapability")
            fail("native ActorGroup source lowering unsupported: "
                 "typed membership capabilities and lifecycle authority required");
        if (token_.kind != Kind::Identifier || (reserved(token_.text) && token_.text != "pattern")) {
            fail("expected non-keyword identifier");
        }
        std::string result(token_.text);
        advance();
        return result;
    }

    static std::string string_literal(std::string_view raw) {
        std::string result;
        auto hex = [](char ch) -> unsigned {
            if (ch >= '0' && ch <= '9') return static_cast<unsigned>(ch - '0');
            if (ch >= 'a' && ch <= 'f') return static_cast<unsigned>(ch - 'a' + 10);
            if (ch >= 'A' && ch <= 'F') return static_cast<unsigned>(ch - 'A' + 10);
            throw std::runtime_error("invalid native string Unicode escape");
        };
        auto unicode = [&](std::size_t& i) {
            if (raw.size() - i < 4) throw std::runtime_error("incomplete native string Unicode escape");
            unsigned value = 0;
            for (unsigned n = 0; n != 4; ++n) value = value * 16 + hex(raw[i++]);
            return value;
        };
        for (std::size_t i = 0; i < raw.size();) {
            char ch = raw[i++];
            if (ch != '\\') { result += ch; continue; }
            if (i == raw.size()) throw std::runtime_error("incomplete native string escape");
            ch = raw[i++];
            if (ch == 'n') result += '\n';
            else if (ch == 'r') result += '\r';
            else if (ch == 't') result += '\t';
            else if (ch != 'u') result += ch;
            else {
                unsigned code = unicode(i);
                if (code >= 0xd800 && code <= 0xdbff) {
                    if (raw.size() - i < 6 || raw[i] != '\\' || raw[i + 1] != 'u')
                        throw std::runtime_error("unpaired native string Unicode surrogate");
                    i += 2;
                    const unsigned low = unicode(i);
                    if (low < 0xdc00 || low > 0xdfff) throw std::runtime_error("unpaired native string Unicode surrogate");
                    code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
                } else if (code >= 0xdc00 && code <= 0xdfff)
                    throw std::runtime_error("unpaired native string Unicode surrogate");
                if (code <= 0x7f) result += static_cast<char>(code);
                else if (code <= 0x7ff) {
                    result += static_cast<char>(0xc0 | (code >> 6)); result += static_cast<char>(0x80 | (code & 63));
                } else if (code <= 0xffff) {
                    result += static_cast<char>(0xe0 | (code >> 12)); result += static_cast<char>(0x80 | ((code >> 6) & 63)); result += static_cast<char>(0x80 | (code & 63));
                } else {
                    result += static_cast<char>(0xf0 | (code >> 18)); result += static_cast<char>(0x80 | ((code >> 12) & 63));
                    result += static_cast<char>(0x80 | ((code >> 6) & 63)); result += static_cast<char>(0x80 | (code & 63));
                }
            }
        }
        return result;
    }

    static bool blank_template_expression(std::string_view source) {
        return std::all_of(source.begin(), source.end(), [](unsigned char ch) {
            return std::isspace(ch) != 0;
        });
    }

    static void validate_template_escape(std::string_view raw, std::size_t& at,
                                         std::size_t origin) {
        if (at == raw.size()) template_error("has unterminated escape", origin);
        const char escaped = raw[at++];
        if (escaped == 'n' || escaped == 'r' || escaped == 't' ||
                escaped == '\\' || escaped == '"' || escaped == '\'' ||
                escaped == '$' || static_cast<unsigned char>(escaped) == 0x60) return;
        if (escaped != 'u') template_error("contains invalid escape", origin);
        if (raw.size() - at < 4) template_error("has incomplete Unicode escape", origin);
        for (unsigned n = 0; n != 4; ++n) {
            const char ch = raw[at++];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                  (ch >= 'A' && ch <= 'F')))
                template_error("contains invalid Unicode escape", origin);
        }
    }

    std::unique_ptr<Expression> template_expression(std::string_view source,
                                                    std::size_t base_offset) {
        Parser nested(source, experimental_owned_int_, experimental_rt_scalar_loop_,
                      false, unsafe_base_offset_ + base_offset);
        auto expr = nested.expression();
        if (nested.token_.kind != Kind::End)
            nested.fail("expected end of template interpolation expression");
        std::function<void(Expression&)> rebase = [&](Expression& node) {
            node.offset += base_offset;
            if (node.left) rebase(*node.left);
            if (node.right) rebase(*node.right);
            if (node.condition) rebase(*node.condition);
            if (node.condition_lhs) rebase(*node.condition_lhs);
            if (node.condition_rhs) rebase(*node.condition_rhs);
            if (node.when_true) rebase(*node.when_true);
            if (node.when_false) rebase(*node.when_false);
            for (auto& arg : node.arguments) rebase(*arg);
        };
        rebase(*expr);
        return expr;
    }

    std::unique_ptr<Expression> pipe_template_literal(std::string_view raw,
                                                      std::size_t origin) {
        atto::pipe_template_v1::Budget budget;
        auto parts = atto::pipe_template_v1::scan_segments(raw, 0, 0, budget);
        // Source spelling remains intact in the token. Decoded text is never
        // decoded again; hole ranges refer to the original source bytes.
        auto text = [&](std::size_t index) {
            auto part = make_expression(Expression::Kind::String, origin);
            part->name = std::move(parts.text[index]);
            return part;
        };
        auto concat = [&](std::unique_ptr<Expression> left,
                          std::unique_ptr<Expression> right) {
            auto node = make_expression(Expression::Kind::Add, right->offset);
            node->left = std::move(left);
            node->right = std::move(right);
            return node;
        };
        auto result = text(0);
        for (std::size_t i = 0; i < parts.holes.size(); ++i) {
            const auto h = parts.holes[i];
            auto value = template_expression(raw.substr(h.begin, h.end-h.begin), origin+h.begin);
            result = concat(std::move(result), std::move(value));
            result = concat(std::move(result), text(i+1));
        }
        return result;
    }

    std::unique_ptr<Expression> template_literal(std::string_view raw,
                                                 std::size_t origin) {
        std::vector<std::unique_ptr<Expression>> pieces;
        std::string literal;
        std::size_t interpolations = 0;
        std::size_t at = 0;
        auto flush_literal = [&] {
            auto part = make_expression(Expression::Kind::String, origin);
            part->name = string_literal(literal);
            pieces.push_back(std::move(part));
            literal.clear();
        };

        while (at < raw.size()) {
            const char ch = raw[at++];
            if (ch == '\\') {
                const std::size_t escape = at;
                validate_template_escape(raw, at, origin);
                literal.append(raw.substr(escape - 1, at - escape + 1));
                continue;
            }
            if (static_cast<unsigned char>(ch) == 0x24 &&
                    at < raw.size() && raw[at] == '{') {
                if (++interpolations > kMaxNativeTemplateInterpolations)
                    template_error("interpolation count limit exceeded (1024)", origin);
                flush_literal();
                const std::size_t expression_start = at + 1;
                const std::size_t close = template_interpolation_close(
                    raw, expression_start, 0, origin);
                const auto source = raw.substr(expression_start, close - expression_start);
                if (source.empty() || blank_template_expression(source))
                    template_error("contains empty interpolation", origin + 1 + expression_start);
                pieces.push_back(template_expression(source, origin + 1 + expression_start));
                at = close + 1;
                continue;
            }
            literal += ch;
        }
        flush_literal();

        auto result = std::move(pieces.front());
        for (std::size_t i = 1; i < pieces.size(); ++i) {
            auto concat = make_expression(Expression::Kind::Add, pieces[i]->offset);
            concat->left = std::move(result);
            concat->right = std::move(pieces[i]);
            result = std::move(concat);
        }
        return result;
    }

    static void validate_expression(const Expression& expr,
                                    const std::unordered_set<std::string>& parameters,
                                    const NativeSignatures& functions,
                                    std::size_t depth = 1) {
        require_expression_depth(depth, expr);
        if (expr.named_pun)
            throw std::runtime_error("E_NAMED_PUN_TYPE_UNSUPPORTED: unresolved nominal Pair/key proof before native lowering");
        switch (expr.kind) {
            case Expression::Kind::ClosedRecur:
                if (!valid_closed_recur(expr)) throw std::runtime_error("E_VALUE_LOOP_PROFILE: invalid closed recur AST");
                return;
            case Expression::Kind::Integer:
            case Expression::Kind::Boolean:
            case Expression::Kind::String:
                return;
            case Expression::Kind::Console:
                if (!expr.console_receiver.empty() &&
                    (parameters.count(expr.console_receiver) || functions.count(expr.console_receiver)))
                    throw std::runtime_error("E_STDOUT_SHADOW: native stdout requires an unshadowed endpoint");
                validate_expression(*expr.left, parameters, functions, depth + 1);
                for (const auto& arg : expr.arguments)
                    validate_expression(*arg, parameters, functions, depth + 1);
                return;
            case Expression::Kind::Variable:
                if (parameters.count(expr.name) == 0) {
                    throw std::runtime_error("unknown parameter '" + expr.name
                                             + "' at byte " + std::to_string(expr.offset));
                }
                return;
            case Expression::Kind::Field:
                validate_expression(*expr.left, parameters, functions, depth + 1);
                return;
            case Expression::Kind::ArrayCall:
                // Named extension calls are lowered to ordinary Call nodes
                // before this validation. Remaining ArrayCall nodes have no
                // checked label-to-formal mapping: never silently discard
                // source labels when invoking a native array operation.
                if (!expr.argument_names.empty() &&
                    expr.argument_names.size() != expr.arguments.size())
                    throw std::runtime_error("invalid native member argument layout");
                for (const auto& label : expr.argument_names)
                    if (!label.empty())
                        throw std::runtime_error(
                            "named native array/member arguments require checked lowering at byte " +
                            std::to_string(expr.offset));
                validate_expression(*expr.left, parameters, functions, depth + 1);
                for (const auto& arg : expr.arguments)
                    validate_expression(*arg, parameters, functions, depth + 1);
                return;
            case Expression::Kind::SumConstruct:
            case Expression::Kind::SumAccess:
            case Expression::Kind::RecordConstruct:
                if (expr.left) validate_expression(*expr.left, parameters, functions, depth + 1);
                for (const auto& arg : expr.arguments)
                    validate_expression(*arg, parameters, functions, depth + 1);
                return;
            case Expression::Kind::Call: {
                const auto found = functions.find(expr.name);
                if (found == functions.end() ||
                    found->second.count(expr.arguments.size()) == 0) {
                    throw std::runtime_error("unknown function or wrong call arity '"
                                             + expr.name + (found == functions.end() ? "': unknown function" : "': call arity mismatch")
                                             + " at byte "
                                             + std::to_string(expr.offset));
                }
                if (!expr.argument_names.empty() &&
                    expr.argument_names.size() != expr.arguments.size())
                    throw std::runtime_error("invalid named call argument layout");
                const auto& signature = found->second.at(expr.arguments.size());
                if (signature.async_source_i64)
                    throw std::runtime_error(
                        "async source call requires checked Future<int> pipeline lowering at byte " +
                        std::to_string(expr.offset));
                const auto& formals = signature.parameters;
                if (expr.type_arguments_present && signature.generics.empty())
                    throw std::runtime_error("call-site type arguments require generic function");
                if (!signature.generics.empty()) {
                    std::unordered_set<std::string> inferred;
                    std::unordered_set<std::string> assigned;
                    std::unordered_set<std::string> holes;
                    std::size_t positional_type = 0;
                    bool saw_named_type = false;
                    if (expr.type_arguments.size() > signature.generics.size())
                        throw std::runtime_error("too many generic type arguments");
                    for (const auto& arg : expr.type_arguments) {
                        std::size_t slot = positional_type;
                        if (!arg.name.empty()) {
                            saw_named_type = true;
                            auto it = std::find_if(signature.generics.begin(), signature.generics.end(),
                                [&](const GenericParameter& candidate) { return candidate.name == arg.name; });
                            if (it == signature.generics.end())
                                throw std::runtime_error("unknown named generic argument '" + arg.name + "'");
                            slot = static_cast<std::size_t>(it - signature.generics.begin());
                        } else {
                            if (saw_named_type)
                                throw std::runtime_error("positional generic argument after named argument");
                            ++positional_type;
                        }
                        const std::string& name = signature.generics.at(slot).name;
                        if (!assigned.insert(name).second)
                            throw std::runtime_error("duplicate generic argument '" + name + "'");
                        if (arg.infer) holes.insert(name);
                        else if (arg.type == "int") inferred.insert(name);
                        else throw std::runtime_error("unsupported native generic type specialization");
                    }
                    // Every native scalar value argument is i64. Only slots that
                    // actually appear in a scalar formal may be inferred.
                    for (const auto& type : signature.parameter_generic_types)
                        if (!type.empty()) inferred.insert(type);
                    for (const auto& slot : signature.generics) {
                        if (inferred.count(slot.name)) continue;
                        if (!holes.count(slot.name) && !slot.default_type.empty()) {
                            if (slot.default_type == "int" || inferred.count(slot.default_type)) {
                                inferred.insert(slot.name);
                                continue;
                            }
                            throw std::runtime_error("cannot resolve dependent default for generic '" + slot.name + "'");
                        }
                        throw std::runtime_error("cannot infer generic parameter '" + slot.name + "'");
                    }
                }
                std::vector<bool> bound(formals.size(), false);
                bool saw_named = false;
                std::size_t positional = 0;
                for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
                    const std::string label = expr.argument_names.empty()
                        ? std::string{} : expr.argument_names[i];
                    std::size_t slot = positional;
                    if (!label.empty()) {
                        saw_named = true;
                        auto it = std::find(formals.begin(), formals.end(), label);
                        if (it == formals.end())
                            throw std::runtime_error("unknown named argument '" + label
                                                     + "' for " + expr.name);
                        slot = static_cast<std::size_t>(it - formals.begin());
                    } else {
                        if (saw_named)
                            throw std::runtime_error("positional argument after named argument");
                        ++positional;
                    }
                    if (slot >= formals.size())
                        throw std::runtime_error(
                            "native positional argument exceeds declared arity for " + expr.name);
                    if (bound[slot])
                        throw std::runtime_error("duplicate binding of parameter '"
                                                 + formals[slot] + "'");
                    bound[slot] = true;
                    // Check nested calls in lexical order, not formal-slot order.
                    validate_expression(*expr.arguments[i], parameters, functions, depth + 1);
                }
                return;
            }
            case Expression::Kind::Cast:
            case Expression::Kind::CheckRefinement:
                validate_expression(*expr.left, parameters, functions, depth + 1);
                return;
            case Expression::Kind::Negate:
            case Expression::Kind::CheckedI32:
            case Expression::Kind::Abs:
            case Expression::Kind::LogicalNot:
            case Expression::Kind::Copy:
            case Expression::Kind::DeepCopy:
            case Expression::Kind::Take:
            case Expression::Kind::Share:
            case Expression::Kind::Borrow:
            case Expression::Kind::BorrowMut:
                validate_expression(*expr.left, parameters, functions, depth + 1);
                return;
            case Expression::Kind::Add:
            case Expression::Kind::Subtract:
            case Expression::Kind::Multiply:
            case Expression::Kind::Divide:
            case Expression::Kind::DivideQuantity:
            case Expression::Kind::Remainder:
            case Expression::Kind::ShiftLeft:
            case Expression::Kind::ShiftRight:
            case Expression::Kind::ShiftUnsignedRight:
            case Expression::Kind::Modulo:
            case Expression::Kind::BitAnd:
            case Expression::Kind::BitOr:
            case Expression::Kind::BitXor:
            case Expression::Kind::Equal:
            case Expression::Kind::NotEqual:
            case Expression::Kind::Less:
            case Expression::Kind::LessEqual:
            case Expression::Kind::Greater:
            case Expression::Kind::GreaterEqual:
            case Expression::Kind::LogicalAnd:
            case Expression::Kind::LogicalOr:
            case Expression::Kind::LogicalXor:
                validate_expression(*expr.left, parameters, functions, depth + 1);
                validate_expression(*expr.right, parameters, functions, depth + 1);
                return;
            case Expression::Kind::Conditional:
                if (expr.condition)
                    validate_expression(*expr.condition, parameters, functions, depth + 1);
                else {
                    validate_expression(*expr.condition_lhs, parameters, functions, depth + 1);
                    validate_expression(*expr.condition_rhs, parameters, functions, depth + 1);
                }
                validate_expression(*expr.when_true, parameters, functions, depth + 1);
                validate_expression(*expr.when_false, parameters, functions, depth + 1);
                return;
        }
        throw std::runtime_error("internal invalid expression kind");
    }

    static const char* scalar_type_name(ScalarType type) {
        return type == ScalarType::String ? "string" : type == ScalarType::Bool ? "bool" : "int";
    }

    // Inspect even statically dead edges. Resolve each overload by name and
    // arity, following recursive call graphs without recursion on the host.
    static void check_conditional_effects(const Expression& root, const NativeSignatures& functions) {
        using Kind = Expression::Kind;
        std::vector<const Expression*> pending{&root};
        std::unordered_set<const Function*> seen;
        while (!pending.empty()) {
            const Expression& e = *pending.back();
            pending.pop_back();
            auto reject = [&] {
                throw std::runtime_error("E_IF_EFFECT: value conditional requires proven pure scalar expressions at byte "
                    + std::to_string(e.offset));
            };
            scalar_children(e, [&](const Expression& child) { pending.push_back(&child); });
            switch (e.kind) {
                case Kind::Integer: case Kind::Boolean: case Kind::String: case Kind::Variable:
                case Kind::Negate: case Kind::Abs: case Kind::LogicalNot: case Kind::Add:
                case Kind::Subtract: case Kind::Multiply: case Kind::Remainder: case Kind::Modulo:
                case Kind::BitAnd: case Kind::BitXor: case Kind::BitOr: case Kind::Equal:
                case Kind::NotEqual: case Kind::Less: case Kind::LessEqual: case Kind::Greater:
                case Kind::GreaterEqual: case Kind::LogicalAnd: case Kind::LogicalOr: case Kind::LogicalXor:
                case Kind::Conditional: case Kind::Cast: case Kind::ShiftLeft: case Kind::ShiftRight:
                case Kind::ShiftUnsignedRight: case Kind::Divide: case Kind::DivideQuantity:
                case Kind::CheckedI32: case Kind::CheckRefinement:
                    continue;
                case Kind::Call: break;
                default: reject();
            }
            auto entry = functions.find(e.name);
            if (entry == functions.end()) reject();
            auto slot = entry->second.find(e.arguments.size());
            if (slot == entry->second.end() || !slot->second.target) reject();
            const auto& fn = *slot->second.target;
            if (!seen.insert(&fn).second) continue;
            if (!fn.result || fn.foreign_import || fn.async_source_i64 || fn.scalar_while ||
                fn.bounded_actor_churn || !fn.statements.empty() || !fn.early_returns.empty() ||
                !fn.actor_spawns.empty() || !fn.source_tasks.empty() || !fn.future_pipelines.empty() ||
                !fn.actor_task_await_name.empty() || !fn.ready_await_actor.empty() ||
                !fn.done_await_actor.empty() || !fn.ready_future_name.empty() ||
                !fn.actor_sends.empty() || !fn.actor_stops.empty() || !fn.actor_actions.empty() ||
                !fn.actor_field_writes.empty() || fn.caught_throw_value || !fn.caught_throw_defers.empty() ||
                !fn.method_owner.empty() || !fn.return_class.empty()) reject();
            for (const auto& local : fn.locals) {
                if (!local.initializer || local.heap_owned || local.native_box_i64 || local.int_array ||
                    !local.class_name.empty() || local.assignable || local.owner_mutable ||
                    !local.task_await_name.empty() || !local.future_await_name.empty()) reject();
                pending.push_back(local.initializer.get());
            }
            pending.push_back(fn.result.get());
        }
    }

    static ScalarType validate_scalar_expression(
            const Expression& expr,
            const std::unordered_map<std::string, ScalarType>& variables,
            const NativeSignatures& functions,
            std::size_t depth = 1) {
        require_expression_depth(depth, expr);
        if (expr.named_pun)
            throw std::runtime_error("E_NAMED_PUN_TYPE_UNSUPPORTED: unresolved nominal Pair/key proof before native lowering");
        auto require_type = [&](ScalarType actual, ScalarType expected, std::string_view where) {
            if (actual != expected)
                throw std::runtime_error(std::string(where) + " requires " +
                    scalar_type_name(expected) + ", got " + scalar_type_name(actual) +
                    " at byte " + std::to_string(expr.offset));
        };
        switch (expr.kind) {
            case Expression::Kind::ClosedRecur:
                if (!valid_closed_recur(expr)) throw std::runtime_error("E_VALUE_LOOP_PROFILE: invalid typed recur AST");
                return expr.resolved_type = ScalarType::I64;
            case Expression::Kind::SumConstruct:
            case Expression::Kind::SumAccess:
                if (expr.left) (void)validate_scalar_expression(*expr.left, variables, functions, depth + 1);
                for (const auto& arg : expr.arguments) (void)validate_scalar_expression(*arg, variables, functions, depth + 1);
                return expr.kind == Expression::Kind::SumAccess ? expr.resolved_type : ScalarType::I64;

            case Expression::Kind::Integer:
                return ScalarType::I64;
            case Expression::Kind::Boolean:
                return ScalarType::Bool;
            case Expression::Kind::String:
                return expr.resolved_type = ScalarType::String;
            case Expression::Kind::Console: {
                if (!expr.console_receiver.empty() &&
                    (variables.count(expr.console_receiver) || functions.count(expr.console_receiver)))
                    throw std::runtime_error("E_STDOUT_SHADOW: native stdout requires an unshadowed endpoint");
                if (expr.console_target != Expression::ConsoleTarget::Stdout &&
                    (!expr.left || expr.left->kind != Expression::Kind::String || !expr.arguments.empty() ||
                     (expr.name != "print" && expr.name != "println") ||
                     expr.left->name.size() > 65536 - static_cast<std::size_t>(expr.name == "println")))
                    throw std::runtime_error("E_STDIO_LITERAL: invalid native diagnostic AST");
                // String, int or bool; int/bool are rendered as text by codegen.
                const ScalarType argument = validate_scalar_expression(*expr.left, variables, functions, depth + 1);
                if (argument != ScalarType::I64 && argument != ScalarType::Bool)
                    require_type(argument, ScalarType::String, "stdio");
                expr.resolved_type = argument;
                expr.console_argument_types.clear();
                if (expr.arguments.size() > 31)
                    throw std::runtime_error("native stdio argument count exceeds 32");
                for (const auto& arg : expr.arguments) {
                    const auto type = validate_scalar_expression(*arg, variables, functions, depth + 1);
                    if (type != ScalarType::I64 && type != ScalarType::Bool)
                        require_type(type, ScalarType::String, "stdio");
                    expr.console_argument_types.push_back(type);
                }
                return ScalarType::I64;
            }
            case Expression::Kind::Variable: {
                const auto found = variables.find(expr.name);
                // Non-scalar class/array/actor names are rejected by ownership
                // if used as scalar values; treat their placeholder as i64 here
                // only so field/borrow syntax can reach that stricter pass.
                return found == variables.end() ? ScalarType::I64 : found->second;
            }
            case Expression::Kind::Field: {
                if (expr.left) {
                    auto found = variables.find(native_place_key(expr));
                    if (found != variables.end()) return found->second;
                }
                return ScalarType::I64;
            }
            case Expression::Kind::ArrayCall: {
                // Defensive duplicate gate: scalar analysis must also reject
                // any unlowered member labels independently of other passes.
                if (!expr.argument_names.empty() &&
                    expr.argument_names.size() != expr.arguments.size())
                    throw std::runtime_error("invalid native member argument layout");
                for (const auto& label : expr.argument_names)
                    if (!label.empty())
                        throw std::runtime_error(
                            "named native array/member arguments require checked lowering at byte " +
                            std::to_string(expr.offset));
                // String.split_literal returns one non-Copy Array<String>
                // owner. The inferred lexical val binding is the only
                // admitted place for the opaque native array handle.
                if (expr.name == "split_literal") {
                    if (!expr.left || expr.arguments.size() != 1)
                        throw std::runtime_error(
                            "String.split_literal requires exactly one String delimiter at byte " +
                            std::to_string(expr.offset));
                    if (validate_scalar_expression(*expr.left, variables, functions, depth + 1)
                            != ScalarType::String)
                        throw std::runtime_error(
                            "String.split_literal requires a String receiver at byte " +
                            std::to_string(expr.offset));
                    if (validate_scalar_expression(*expr.arguments.front(), variables, functions, depth + 1)
                            != ScalarType::String)
                        throw std::runtime_error(
                            "String.split_literal requires a String delimiter at byte " +
                            std::to_string(expr.offset));
                    return expr.resolved_type = ScalarType::I64;
                }
                // String.contains_literal(String) is a scalar, pure,
                // length-delimited native operation, never an array handle.
                if (expr.name == "contains_literal") {
                    if (!expr.left || expr.arguments.size() != 1)
                        throw std::runtime_error(
                            "String.contains_literal requires exactly one String argument at byte " +
                            std::to_string(expr.offset));
                    if (validate_scalar_expression(*expr.left, variables, functions, depth + 1)
                            != ScalarType::String)
                        throw std::runtime_error(
                            "String.contains_literal requires a String receiver at byte " +
                            std::to_string(expr.offset));
                    if (validate_scalar_expression(*expr.arguments.front(), variables, functions, depth + 1)
                            != ScalarType::String)
                        throw std::runtime_error(
                            "String.contains_literal requires a String needle at byte " +
                            std::to_string(expr.offset));
                    return expr.resolved_type = ScalarType::Bool;
                }
                std::string receiver;
                if (expr.left) receiver = native_place_key(*expr.left);
                const auto element_slot = variables.find(receiver + ".$element");
                const ScalarType element = element_slot == variables.end() ? ScalarType::I64 : element_slot->second;
                const std::size_t expected = expr.name == "get" ||
                    expr.name == "get_copy" || expr.name == "add"
                    ? 1 : expr.name == "set" ? 2 : 0;
                if (expected == 0 || expr.arguments.size() != expected)
                    throw std::runtime_error("native Array<int> effect supports only add(value) or set(index,value); scalar expression supports only get(index) at byte " +
                        std::to_string(expr.offset));
                for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
                    const auto& argument = expr.arguments[i];
                    const ScalarType actual = validate_scalar_expression(
                        *argument, variables, functions, depth + 1);
                    const bool index = (expr.name == "get" ||
                        expr.name == "get_copy" || expr.name == "set") && i == 0;
                    if (actual != (index ? ScalarType::I64 : element))
                        throw std::runtime_error(std::string(element == ScalarType::I64
                            ? "native Array<int> arguments require int, got "
                            : "native Array<String> argument type mismatch, got ") +
                            std::string(scalar_type_name(actual)) + " at byte " +
                            std::to_string(argument->offset));
                }
                // A checked Copy read is an opaque tagged Option<int> sum
                // with i64 ABI handle. The sum resolver proves the element
                // kind; it must never become an untagged raw int alias.
                if (expr.name == "get_copy" &&
                    (element != ScalarType::I64 || expr.sum_type != "Option<int>"))
                    throw std::runtime_error(
                        "native Array.get_copy requires proven Copy<int> and Option<int> sum lowering");
                return expr.resolved_type = expr.name == "get" ? element : ScalarType::I64;
            }
            case Expression::Kind::RecordConstruct:
                for (const auto& arg : expr.arguments)
                    validate_scalar_expression(*arg, variables, functions, depth + 1);
                return ScalarType::I64; // nominal record validation follows, never a guest integer
            case Expression::Kind::Call: {
                const auto family = functions.find(expr.name);
                if (family == functions.end() ||
                        !family->second.count(expr.arguments.size()))
                    throw std::runtime_error("unknown function or wrong call arity '" +
                        expr.name + (family == functions.end() ? "': unknown function" : "': call arity mismatch") + " at byte " + std::to_string(expr.offset));
                const auto& signature = family->second.at(expr.arguments.size());
                if (signature.async_source_i64)
                    throw std::runtime_error(
                        "async source call requires checked Future<int> pipeline lowering at byte " +
                        std::to_string(expr.offset));
                std::vector<bool> bound(signature.parameters.size(), false);
                std::size_t positional = 0;
                bool named_seen = false;
                for (std::size_t i = 0; i < expr.arguments.size(); ++i) {
                    const std::string label = expr.argument_names.empty()
                        ? std::string{} : expr.argument_names[i];
                    std::size_t slot = positional;
                    if (!label.empty()) {
                        named_seen = true;
                        auto it = std::find(signature.parameters.begin(),
                            signature.parameters.end(), label);
                        if (it == signature.parameters.end())
                            throw std::runtime_error("unknown named argument '" + label + "'");
                        slot = static_cast<std::size_t>(it - signature.parameters.begin());
                    } else {
                        if (named_seen)
                            throw std::runtime_error("positional argument after named argument");
                        ++positional;
                    }
                    if (slot >= signature.parameters.size() || bound[slot])
                        throw std::runtime_error("duplicate native scalar argument binding");
                    bound[slot] = true;
                    const ScalarType actual = validate_scalar_expression(
                        *expr.arguments[i], variables, functions, depth + 1);
                    if (signature.parameter_is_scalar[slot] &&
                            actual != signature.parameter_scalar_types[slot])
                        throw std::runtime_error("argument '" + signature.parameters[slot] +
                            "' requires " + scalar_type_name(signature.parameter_scalar_types[slot]) +
                            ", got " + scalar_type_name(actual) + " at byte " +
                            std::to_string(expr.arguments[i]->offset));
                }
                // Ownership/expression-context admission separately rejects
                // a void call where a scalar value is required. Returning the
                // placeholder here lets statement-position void calls reuse the
                // exact same typed argument binder.
                return signature.returns_void ? ScalarType::I64 : signature.return_type;
            }
            case Expression::Kind::Cast: {
                // An untagged sum/record/array handle is not a scalar. Never
                // let its current i64 machine representation masquerade as int.
                if (expr.left->kind == Expression::Kind::SumConstruct ||
                        expr.left->kind == Expression::Kind::SumAccess ||
                        expr.left->kind == Expression::Kind::RecordConstruct ||
                        expr.left->kind == Expression::Kind::ArrayCall)
                    throw std::runtime_error(
                        "native scalar cast cannot reinterpret a nominal or aggregate handle");
                const ScalarType actual = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                if (actual != expr.cast_target)
                    throw std::runtime_error("impossible native cast: " +
                        std::string(scalar_type_name(actual)) + " as " +
                        scalar_type_name(expr.cast_target) + " at byte " +
                        std::to_string(expr.offset));
                return expr.resolved_type = expr.cast_target;
            }
            case Expression::Kind::Negate:
            case Expression::Kind::CheckedI32: {
                ScalarType operand = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                require_type(operand, ScalarType::I64, "unary '-'");
                return ScalarType::I64;
            }
            case Expression::Kind::CheckRefinement: {
                ScalarType operand = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                require_type(operand, ScalarType::I64, "checked refinement");
                return ScalarType::I64;
            }
            case Expression::Kind::Abs: {
                ScalarType operand = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                require_type(operand, ScalarType::I64, "Math.abs");
                return ScalarType::I64;
            }
            case Expression::Kind::LogicalNot: {
                ScalarType operand = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                require_type(operand, ScalarType::Bool, "logical '!'");
                return ScalarType::Bool;
            }
            case Expression::Kind::Copy:
            case Expression::Kind::Take:
            case Expression::Kind::Share:
            case Expression::Kind::Borrow:
            case Expression::Kind::BorrowMut:
                return validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
            case Expression::Kind::DeepCopy: {
                auto operand = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                if (operand != ScalarType::I64 && operand != ScalarType::Bool)
                    throw std::runtime_error(
                        "E_COPY_GRAPH_UNPROVEN: copy!! requires an int or bool value at byte " +
                        std::to_string(expr.offset));
                return expr.resolved_type = operand;
            }
            case Expression::Kind::Add: {
                auto left = validate_scalar_expression(*expr.left, variables, functions, depth + 1);
                auto right = validate_scalar_expression(*expr.right, variables, functions, depth + 1);
                if (left == ScalarType::String) require_type(right, ScalarType::String, "string concatenation");
                else {
                    require_type(left, ScalarType::I64, "arithmetic");
                    require_type(right, ScalarType::I64, "arithmetic");
                }
                return expr.resolved_type = left;
            }
            case Expression::Kind::Subtract:
            case Expression::Kind::Multiply:
            case Expression::Kind::Divide:
            case Expression::Kind::DivideQuantity:
            case Expression::Kind::Remainder:
            case Expression::Kind::ShiftLeft:
            case Expression::Kind::ShiftRight:
            case Expression::Kind::ShiftUnsignedRight:
            case Expression::Kind::Modulo:
            case Expression::Kind::BitAnd:
            case Expression::Kind::BitOr:
            case Expression::Kind::BitXor: {
                ScalarType left = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                ScalarType right = validate_scalar_expression(
                    *expr.right, variables, functions, depth + 1);
                if (expr.kind == Expression::Kind::BitXor &&
                    (left == ScalarType::Bool || right == ScalarType::Bool))
                    throw std::runtime_error(
                        "boolean '^^' operator is not allowed: '^^' is integer XOR; use Xor(bool, bool)");
                require_type(left, ScalarType::I64, "arithmetic");
                require_type(right, ScalarType::I64, "arithmetic");
                return ScalarType::I64;
            }
            case Expression::Kind::Less:
            case Expression::Kind::LessEqual:
            case Expression::Kind::Greater:
            case Expression::Kind::GreaterEqual: {
                ScalarType left = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                ScalarType right = validate_scalar_expression(
                    *expr.right, variables, functions, depth + 1);
                require_type(left, ScalarType::I64, "ordered comparison");
                require_type(right, ScalarType::I64, "ordered comparison");
                return ScalarType::Bool;
            }
            case Expression::Kind::Equal:
            case Expression::Kind::NotEqual: {
                ScalarType left = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                ScalarType right = validate_scalar_expression(
                    *expr.right, variables, functions, depth + 1);
                if (left != right)
                    throw std::runtime_error("equality operands require the same scalar type at byte " +
                        std::to_string(expr.offset));
                return ScalarType::Bool;
            }
            case Expression::Kind::LogicalAnd:
            case Expression::Kind::LogicalOr:
            case Expression::Kind::LogicalXor: {
                ScalarType left = validate_scalar_expression(
                    *expr.left, variables, functions, depth + 1);
                ScalarType right = validate_scalar_expression(
                    *expr.right, variables, functions, depth + 1);
                require_type(left, ScalarType::Bool, "logical operator");
                require_type(right, ScalarType::Bool, "logical operator");
                return ScalarType::Bool;
            }
            case Expression::Kind::Conditional: {
                ScalarType condition = expr.condition
                    ? validate_scalar_expression(*expr.condition, variables, functions, depth + 1)
                    : ScalarType::Bool;
                require_type(condition, ScalarType::Bool, "ternary condition");
                ScalarType when_true = validate_scalar_expression(
                    *expr.when_true, variables, functions, depth + 1);
                ScalarType when_false = validate_scalar_expression(
                    *expr.when_false, variables, functions, depth + 1);
                if (when_true != when_false)
                    throw std::runtime_error("ternary arms require a common scalar type at byte " +
                        std::to_string(expr.offset));
                check_conditional_effects(expr, functions);
                return when_true;
            }
        }
        throw std::runtime_error("internal invalid native scalar expression kind");
    }

    static bool contains_callable_invocation(
            const Expression* expr, std::size_t depth = 1) {
        if (!expr) return false;
        require_expression_depth(depth, *expr);
        if (expr->kind == Expression::Kind::SumConstruct || expr->kind == Expression::Kind::SumAccess || expr->kind == Expression::Kind::RecordConstruct || expr->kind == Expression::Kind::Call ||
            expr->kind == Expression::Kind::ArrayCall) return true;
        if (contains_callable_invocation(expr->left.get(), depth + 1) ||
            contains_callable_invocation(expr->right.get(), depth + 1) ||
            contains_callable_invocation(expr->condition.get(), depth + 1) ||
            contains_callable_invocation(expr->condition_lhs.get(), depth + 1) ||
            contains_callable_invocation(expr->condition_rhs.get(), depth + 1) ||
            contains_callable_invocation(expr->when_true.get(), depth + 1) ||
            contains_callable_invocation(expr->when_false.get(), depth + 1)) return true;
        for (const auto& item : expr->arguments)
            if (contains_callable_invocation(item.get(), depth + 1)) return true;
        return false;
    }

    static void validate_declared_effects(const Function& fn, const Program& program) {
        if (!fn.has_declared_effects || fn.foreign_import) return;
        if (!fn.actor_spawns.empty() || !fn.ready_await_actor.empty()
                || !fn.done_await_actor.empty()
                || !fn.actor_sends.empty() || !fn.actor_stops.empty()
                || !fn.actor_field_writes.empty()) {
            throw std::runtime_error(
                "using effects on actor actions requires trusted actor effect summaries");
        }
        for (const auto& local : fn.locals) {
            bool allocates_class_array = false;
            if (local.new_class) {
                const auto cls = std::find_if(program.classes.begin(), program.classes.end(),
                    [&](const ClassDecl& item) { return item.name == local.class_name; });
                if (cls != program.classes.end())
                    allocates_class_array = std::any_of(cls->fields.begin(), cls->fields.end(),
                        [](const ClassField& field) { return field.int_array; });
            }
            if ((local.heap_owned || local.int_array || allocates_class_array) &&
                    !fn.declared_effects.has(FunctionEffect::Alloc))
                throw std::runtime_error(
                    "owned allocation violates using signature without alloc");
            if (contains_callable_invocation(local.initializer.get()))
                throw std::runtime_error(
                    "using effects require transitive call summaries");
        }
        std::function<void(const Statement&)> validate_statement_effects;
        validate_statement_effects = [&](const Statement& stmt) {
            if (stmt.kind == Statement::Kind::UsingTelemetrySpan)
                throw std::runtime_error(
                    "native instrumentation scopes require checked effect summaries");
            if (stmt.kind == Statement::Kind::ArrayCommitFilled &&
                    !fn.declared_effects.has(FunctionEffect::Alloc))
                throw std::runtime_error("filled array commit violates using signature without alloc");
            if (contains_callable_invocation(stmt.expression.get()) ||
                    contains_callable_invocation(stmt.condition.get()) ||
                    contains_callable_invocation(stmt.condition_lhs.get()) ||
                    contains_callable_invocation(stmt.condition_rhs.get()) ||
                    (stmt.branch_local &&
                        contains_callable_invocation(stmt.branch_local->initializer.get())))
                throw std::runtime_error("using effects require transitive call summaries");
            if (stmt.kind == Statement::Kind::ArrayCommitFilled) {
                if (contains_callable_invocation(stmt.array_commit_length.get()))
                    throw std::runtime_error("filled array commit requires pure scalar length");
                for (const auto& item : stmt.array_commit_values)
                    if (contains_callable_invocation(item.get()))
                        throw std::runtime_error("filled array commit requires pure scalar fills");
            }
            for (const auto& nested : stmt.then_statements)
                validate_statement_effects(nested);
            for (const auto& nested : stmt.else_statements)
                validate_statement_effects(nested);
        };
        for (const auto& stmt : fn.statements)
            validate_statement_effects(stmt);
        for (const auto& guard : fn.early_returns)
            if (contains_callable_invocation(guard.condition.get()) ||
                contains_callable_invocation(guard.lhs.get()) ||
                contains_callable_invocation(guard.rhs.get()) ||
                contains_callable_invocation(guard.result.get()))
                throw std::runtime_error("using effects require transitive call summaries");
        if (contains_callable_invocation(fn.result.get())) {
            // M1-only direct foreign call; source cannot launder a foreign
            // effect through a pure helper, nested call or arbitrary symbol.
            const auto* call = fn.result.get();
            const bool approved = program.foreign_i64_granted &&
                fn.name == "main" && fn.parameters.empty() &&
                fn.declared_effects.bits ==
                    static_cast<std::uint32_t>(FunctionEffect::Ffi) &&
                fn.locals.empty() && fn.statements.empty() &&
                fn.early_returns.empty() &&
                call && call->kind == Expression::Kind::Call &&
                call->name == "atto_add_i64" && call->arguments.size() == 2 &&
                std::all_of(call->arguments.begin(), call->arguments.end(),
                    [](const std::unique_ptr<Expression>& arg) {
                        return arg && (arg->kind == Expression::Kind::Integer ||
                            (arg->kind == Expression::Kind::Negate && arg->left &&
                             arg->left->kind == Expression::Kind::Integer));
                    });
            if (!approved)
                throw std::runtime_error(fn.declared_effects.has(FunctionEffect::Ffi)
                    ? "using ffi requires one directly admitted static foreign i64 call"
                    : "using effects require transitive call summaries");
            // This first direct-call M1 profile admits literal arguments only.
            // Check their mathematical sum before any native C code executes:
            // neither an untrusted foreign function nor signed C overflow is
            // an acceptable substitute for the checked Atto int contract.
            const auto signed_literal = [](const Expression& arg) -> std::int64_t {
                return arg.kind == Expression::Kind::Integer
                    ? arg.integer : -arg.left->integer;
            };
            const std::int64_t lhs = signed_literal(*call->arguments[0]);
            const std::int64_t rhs = signed_literal(*call->arguments[1]);
            // Portable even for 32-bit native C++ hosts: no __int128 or
            // evaluation of an overflowing signed addition is required.
            if ((rhs > 0 && lhs > std::numeric_limits<std::int64_t>::max() - rhs) ||
                    (rhs < 0 && lhs < std::numeric_limits<std::int64_t>::min() - rhs))
                throw std::runtime_error("foreign i64 checked arithmetic overflow");
        }
    }

    static void validate(const Program& program) {
        validate_type_only_declarations(program);
        const NativeClassLayouts layouts(program);
        std::unordered_set<std::string> classes;
        for (const auto& cls : program.classes) {
            if (cls.constructor_exported && !cls.exported)
                throw std::runtime_error("public constructor requires a public class");
            if (!classes.insert(cls.name).second)
                throw std::runtime_error("duplicate class declaration '" + cls.name + "'");
        }
        // A naked CLI flag must not install ambient FFI authority in an
        // otherwise ordinary compilation. M1 admits precisely one bound
        // import and one direct effect-qualified main, no extra call graph.
        if (program.foreign_i64_granted) {
            const auto imports = std::count_if(
                program.functions.begin(), program.functions.end(),
                [](const Function& f) { return f.foreign_import; });
            const auto mains = std::count_if(
                program.functions.begin(), program.functions.end(),
                [](const Function& f) { return f.name == "main" && !f.foreign_import; });
            if (imports != 1 || mains != 1 || program.functions.size() != 2 ||
                    !program.actors.empty() || !program.classes.empty() ||
                    !program.generators.empty() || !program.cooperative_loops.empty() ||
                    !program.module.empty() || !program.imports.empty())
                throw std::runtime_error(
                    "M1 ffi grant requires exactly one approved extern and one standalone main");
            const auto it = std::find_if(program.functions.begin(), program.functions.end(),
                [](const Function& fn) { return fn.name == "main" && !fn.foreign_import; });
            const Function& entry = *it; // mains==1 above
            if (!entry.parameters.empty() || !entry.has_declared_effects ||
                    entry.declared_effects.bits !=
                        static_cast<std::uint32_t>(FunctionEffect::Ffi) ||
                    !entry.locals.empty() || !entry.statements.empty() ||
                    !entry.early_returns.empty() || !entry.actor_spawns.empty() ||
                    !entry.actor_actions.empty() || entry.caught_throw_value ||
                    !entry.result || entry.result->kind != Expression::Kind::Call ||
                    entry.result->name != "atto_add_i64" ||
                    entry.result->arguments.size() != 2)
                throw std::runtime_error(
                    "M1 ffi grant must be consumed by an exact effect-qualified main call");
        }
        NativeSignatures functions;
        for (const auto& fn : program.functions) {
            if (fn.foreign_import) {
                if (!program.foreign_i64_granted || !program.module.empty() ||
                        !program.imports.empty() || !program.actors.empty() ||
                        !program.classes.empty() || fn.name != "atto_add_i64" ||
                        fn.exported || fn.native_internal || fn.async_source_i64 ||
                        !fn.has_declared_effects ||
                        fn.parameters.size() != 2 || fn.returns_void ||
                        fn.return_type != ScalarType::I64 ||
                        fn.declared_effects.bits !=
                            static_cast<std::uint32_t>(FunctionEffect::Ffi))
                    throw std::runtime_error("ffi native import denied: trusted host grant and exact static i64 contract required");
                for (const auto& p : fn.parameters)
                    if (p.mode != Parameter::Mode::Value ||
                            p.scalar_type != ScalarType::I64 ||
                            !p.class_name.empty() || !p.sum_type.empty())
                        throw std::runtime_error("ffi native import parameter type must be value int");
            } else if (fn.name == "atto_add_i64") {
                throw std::runtime_error("reserved ffi native linker symbol cannot have a source body");
            }
            // Reject hand-constructed or incorrectly deserialized programs:
            // parser-only pending aliases never enter ownership or LLVM ABI.
            if (!fn.pending_return_type_alias.empty())
                throw std::runtime_error("unresolved native scalar return type before ABI admission");
            for (const auto& parameter : fn.parameters)
                if (!parameter.pending_type_alias.empty())
                    throw std::runtime_error("unresolved native scalar parameter type before ABI admission");
            validate_declared_effects(fn, program);
            // A source function without the declared ffi effect must never
            // reach the foreign linker, even via nested expression trees or
            // a pure-looking helper. This gate precedes every codegen path.
            std::function<bool(const Expression*)> foreign_call;
            foreign_call = [&](const Expression* expr) -> bool {
                if (!expr) return false;
                if (expr->kind == Expression::Kind::Call &&
                        expr->name == "atto_add_i64") return true;
                if (foreign_call(expr->left.get()) ||
                        foreign_call(expr->right.get()) ||
                        foreign_call(expr->condition.get()) ||
                        foreign_call(expr->condition_lhs.get()) ||
                        foreign_call(expr->condition_rhs.get()) ||
                        foreign_call(expr->when_true.get()) ||
                        foreign_call(expr->when_false.get())) return true;
                for (const auto& arg : expr->arguments)
                    if (foreign_call(arg.get())) return true;
                return false;
            };
            std::function<bool(const Statement&)> statement_has_ffi;
            statement_has_ffi = [&](const Statement& stmt) {
                if (foreign_call(stmt.expression.get()) ||
                        foreign_call(stmt.condition.get()) ||
                        foreign_call(stmt.condition_lhs.get()) ||
                        foreign_call(stmt.condition_rhs.get()) ||
                        foreign_call(stmt.array_commit_length.get()) ||
                        foreign_call(stmt.loop_step.get()) ||
                        (stmt.branch_local &&
                         foreign_call(stmt.branch_local->initializer.get())))
                    return true;
                for (const auto& arg : stmt.array_commit_values)
                    if (foreign_call(arg.get())) return true;
                for (const auto& nested : stmt.then_statements)
                    if (statement_has_ffi(nested)) return true;
                for (const auto& nested : stmt.else_statements)
                    if (statement_has_ffi(nested)) return true;
                return false;
            };
            bool uses_ffi = foreign_call(fn.result.get()) ||
                foreign_call(fn.caught_throw_value.get());
            for (const auto& local : fn.locals)
                uses_ffi = uses_ffi || foreign_call(local.initializer.get());
            for (const auto& stmt : fn.statements)
                uses_ffi = uses_ffi || statement_has_ffi(stmt);
            for (const auto& guard : fn.early_returns)
                uses_ffi = uses_ffi || foreign_call(guard.condition.get()) ||
                    foreign_call(guard.result.get());
            if (uses_ffi && (!fn.has_declared_effects ||
                    fn.declared_effects.bits !=
                        static_cast<std::uint32_t>(FunctionEffect::Ffi) ||
                    !program.foreign_i64_granted || fn.name != "main" ||
                    fn.parameters.size() != 0 ||
                    !fn.result || fn.result->kind != Expression::Kind::Call ||
                    fn.result->name != "atto_add_i64")) {
                throw std::runtime_error(
                    "foreign i64 call requires trusted grant, main using ffi and direct effectful return");
            }
            // Native scoped spans are currently non-suspending AOT regions.
            // Opaque TLS tokens must never cross an actor/scheduler carrier
            // transition before task-owned tracing frames are implemented.
            std::function<bool(const Statement&)> contains_scope =
                [&](const Statement& stmt) -> bool {
                    return stmt.kind == Statement::Kind::UsingTelemetrySpan
                        || std::any_of(stmt.then_statements.begin(),
                                stmt.then_statements.end(), contains_scope)
                        || std::any_of(stmt.else_statements.begin(),
                                stmt.else_statements.end(), contains_scope);
                };
            const bool scoped_telemetry = std::any_of(fn.statements.begin(),
                fn.statements.end(), contains_scope);
            if (scoped_telemetry && (fn.async_source_i64
                    || !fn.source_tasks.empty() || !fn.future_pipelines.empty()
                    || !fn.ready_await_actor.empty() || !fn.done_await_actor.empty()
                    || !fn.actor_spawns.empty() || !fn.actor_actions.empty()
                    || !fn.actor_field_writes.empty())) {
                throw std::runtime_error(
                    "native telemetry using requires a non-suspending function"
                    " with no actor carrier migration");
            }
            std::function<bool(const Statement&)> ordered_frame = [&](const Statement& s) {
                return s.kind == Statement::Kind::ScopedLocal || s.kind == Statement::Kind::ScalarWrite ||
                    std::any_of(s.then_statements.begin(), s.then_statements.end(), ordered_frame) ||
                    std::any_of(s.else_statements.begin(), s.else_statements.end(), ordered_frame);
            };
            if ((!fn.ready_await_actor.empty() || !fn.done_await_actor.empty()) &&
                    std::any_of(fn.statements.begin(), fn.statements.end(), ordered_frame))
                throw std::runtime_error("native source await requires continuation-aware statement lowering");
            // Compiler-owned ABI imports and generated exports may be
            // inserted before source function definitions. LLVM silently
            // renames duplicate Function::Create symbols (e.g. abort.1),
            // which would disconnect source identity from the actual linker
            // symbol. Reject unqualified native/wasm symbols *before* IR.
            // Module-qualified names are emitted as module.name and do not
            // collide at the ELF/Wasm symbol boundary.
            if (fn.name.rfind("oreslang_int_array_", 0) == 0)
                throw std::runtime_error("reserved native Array<int> ABI symbol");
            if (program.module.empty()) {
                const bool runtime_symbol =
                    fn.name == "abort" ||
                    fn.name == "__oreslang_guest_main" ||
                    // String region, substring predicate and split iterator
                    // are compiler-owned C ABIs. A guest function must not
                    // shadow their linker symbols or provoke LLVM auto-rename.
                    fn.name.rfind("ores_string_", 0) == 0 ||
                    fn.name.rfind("oreslang_owned_i64_region_", 0) == 0 ||
                    fn.name.rfind("ores_actor_i64_heap_", 0) == 0 ||
                    fn.name.rfind("oreslang_source_actor_", 0) == 0 ||
                    fn.name.rfind("oreslang_source_task_", 0) == 0 ||
                    fn.name.rfind("oreslang_source_continuation_", 0) == 0 ||
                    fn.name.rfind("oreslang_actor_", 0) == 0 ||
                    fn.name.rfind("atto_actor_", 0) == 0 ||
                    fn.name.rfind("atto_source_actor_", 0) == 0 ||
                    fn.name.rfind("oreslang_wasm_actor_", 0) == 0 ||
                    fn.name.rfind("oreslang_rt_gen_", 0) == 0 ||
                    fn.name.rfind("ores_native_telemetry_", 0) == 0;
                if (runtime_symbol)
                    throw std::runtime_error("reserved native runtime ABI symbol '" +
                        fn.name + "'");
            }
            if (std::count_if(fn.locals.begin(), fn.locals.end(),
                    [](const LocalBinding& local) { return local.int_array; }) > 64)
                throw std::runtime_error("native Array<int> owner limit exceeded (64)");
            // Overload identity is strictly name and explicit argument count.
            // Parameter types, borrow modes and returns cannot select a slot.
            if (fn.name == "main" && functions.count("main"))
                throw std::runtime_error("duplicate native entrypoint 'main'; main cannot be overloaded");
            NativeCallSignature signature;
            signature.target = &fn;
            signature.generics = fn.generic_parameters;
            for (const auto& param : fn.parameters) {
                signature.parameters.push_back(param.name);
                signature.parameter_generic_types.push_back(param.generic_type);
                signature.parameter_scalar_types.push_back(param.scalar_type);
                signature.parameter_is_scalar.push_back(
                    param.class_name.empty() && param.generic_type.empty() && param.sum_type.empty());
            }
            signature.return_type = fn.return_type;
            signature.returns_void = fn.returns_void;
            signature.async_source_i64 = fn.async_source_i64;
            if (!functions[fn.name].emplace(fn.parameters.size(), std::move(signature)).second)
                throw std::runtime_error("function '" + fn.name + "' already has arity "
                    + std::to_string(fn.parameters.size()) +
                    "; parameter and return types do not select overloads at byte " +
                    std::to_string(fn.offset));
            std::unordered_set<std::string> params;
            for (const auto& param : fn.parameters) {
                if (!params.insert(param.name).second) {
                    throw std::runtime_error("duplicate parameter '" + param.name
                                             + "' at byte " + std::to_string(fn.offset));
                }
            }
        }
        if (!program.generators.empty() &&
                (!program.module.empty() || !program.classes.empty() || !program.actors.empty()))
            throw std::runtime_error(
                "native generator v1 cannot mix with module/class/actor lowering yet");
        std::unordered_set<std::string> generator_names;
        for (const auto& generator : program.generators) {
            const auto function_it = functions.find(generator.name);
            const bool zero_arity_function =
                function_it != functions.end() && function_it->second.count(0) != 0;
            if (generator.name == "main" || zero_arity_function ||
                    classes.count(generator.name) ||
                    !generator_names.insert(generator.name).second)
                throw std::runtime_error(
                    "duplicate generator/function/class symbol '" + generator.name + "'");
            if (generator.yields.size() > 4096)
                throw std::runtime_error("native generator v1 exceeds 4096 yielded elements");
            if (generator.name.rfind("oreslang_rt_gen_", 0) == 0)
                throw std::runtime_error("reserved native generator ABI symbol");
        }

        std::unordered_map<std::string, const ActorDecl*> actor_types;
        for (const auto& actor : program.actors) {
            if (!actor_types.emplace(actor.name, &actor).second || classes.count(actor.name)
                    || functions.count(actor.name))
                throw std::runtime_error("duplicate actor/class/function symbol '" + actor.name + "'");
            std::unordered_set<std::string> fields;
            std::unordered_set<std::string> mutables;
            const std::unordered_set<std::string> empty;
            for (const auto& field : actor.fields) {
                validate_expression(*field.initializer, empty, {});
                if (!fields.insert(field.name).second)
                    throw std::runtime_error("duplicate actor field '" + field.name + "'");
                if (field.field_mutable) mutables.insert(field.name);
            }
            const auto& method = actor.on_message;
            const std::string& parameter = method.parameters.at(0).name;
            if (!fields.insert(parameter).second)
                throw std::runtime_error("actor parameter shadows field '" + parameter + "'");
            // Validate in declaration order. An owned actor-handler local
            // becomes visible only AFTER its initializer is fully checked.
            // Never treat a forward reference as an arbitrary field or let
            // an undefined identifier reach LLVM slot lookup.
            for (const auto& local : method.locals) {
                if (!local.heap_owned || local.owner_mutable || !local.initializer)
                    throw std::runtime_error(
                        "native actor owned local requires immutable initialized slot");
                validate_expression(*local.initializer, fields, functions);
                if (!fields.insert(local.name).second)
                    throw std::runtime_error(
                        "actor owned local shadows field, parameter or previous owner '" +
                        local.name + "'");
            }
            for (const auto& write : method.actor_field_writes) {
                if (!mutables.count(write.field))
                    throw std::runtime_error("cannot assign immutable or unknown actor field '" + write.field + "'");
                validate_expression(*write.expression, fields, functions);
            }
            // Staging the syntax is NOT sufficient to admit a producer.
            // Re-check its typed, capture-free ownership at the semantic
            // boundary, independently of the parser's lexical shape guard.
            if (!method.actor_task_await_name.empty()) {
                if (method.source_tasks.size() != 1 ||
                        !method.source_tasks.front().awaited ||
                        !method.source_tasks.front().result ||
                        method.source_tasks.front().name !=
                            method.actor_task_await_name ||
                        !native_capture_free_task_tree(
                            *method.source_tasks.front().result))
                    throw std::runtime_error(
                        "ATTO_TASK_E_ACTOR_CAPTURE: invalid actor task provenance or capture");
                const std::unordered_map<std::string, ScalarType> no_captures;
                if (validate_scalar_expression(
                        *method.source_tasks.front().result,
                        no_captures, functions) != ScalarType::I64)
                    throw std::runtime_error(
                        "ATTO_TASK_E_ACTOR_TASK_TYPE: Task<int> producer must return int");
            }
            validate_expression(*method.result, fields, functions);
            if (functions.count("oreslang_actor_" + actor.name + "_init") ||
                    functions.count("oreslang_actor_" + actor.name + "_on_message"))
                throw std::runtime_error("conflicting generated actor symbol");
        }
        // Same-file contracts are compile-time structural checks. Requiring
        // matching *public* members prevents accidental admission through
        // private functions that external callers cannot invoke.
        std::unordered_map<std::string, const ModuleContract*> available_contracts;
        for (const auto& contract : program.contracts) {
            if (!available_contracts.emplace(contract.name, &contract).second) {
                throw std::runtime_error("duplicate native module contract '" + contract.name + "'");
            }
        }
        std::unordered_set<std::string> seen_contracts;
        for (const auto& ref : program.conforms) {
            if (!seen_contracts.insert(ref).second) {
                throw std::runtime_error("duplicate native conforms contract '" + ref + "'");
            }
            const auto contract_it = available_contracts.find(ref);
            if (contract_it == available_contracts.end()) {
                throw std::runtime_error("unknown native module contract '" + ref + "'");
            }
            for (const auto& required : contract_it->second->methods) {
                const auto fn = std::find_if(program.functions.begin(),
                        program.functions.end(), [&](const Function& candidate) {
                            return candidate.name == required.name;
                        });
                if (fn == program.functions.end() || !fn->exported) {
                    throw std::runtime_error("missing public native module contract method '"
                            + ref + "." + required.name + "'");
                }
                if (fn->returns_void || !fn->return_sum.empty()) {
                    throw std::runtime_error("native module contract requires int return");
                }
                if (fn->parameters.size() != required.parameter_modes.size()) {
                    throw std::runtime_error("native module contract parameter arity mismatch '"
                            + ref + "." + required.name + "'");
                }
                for (std::size_t n = 0; n < required.parameter_modes.size(); ++n) {
                    if (!fn->parameters[n].class_name.empty() || !fn->parameters[n].sum_type.empty() ||
                            fn->parameters[n].mode != required.parameter_modes[n]) {
                        throw std::runtime_error("native module contract ownership mode mismatch '"
                                + ref + "." + required.name + "'");
                    }
                }
            }
        }
        for (const auto& fn : program.functions) {
            std::unordered_set<std::string> params;
            for (const auto& param : fn.parameters) params.insert(param.name);
            std::unordered_set<std::string> live_actors;
            std::unordered_map<std::string, const ActorDecl*> references;
            if (!fn.actor_spawns.empty() || !fn.ready_await_actor.empty()
                    || !fn.done_await_actor.empty()
                    || !fn.actor_sends.empty() || !fn.actor_stops.empty()) {
                if (fn.name != "main" || !fn.parameters.empty() || fn.returns_void ||
                        !fn.early_returns.empty() || !fn.statements.empty())
                    throw std::runtime_error(
                        "source actor bootstrap requires zero-argument int main without early returns");
            }
            if (fn.bounded_actor_churn && !valid_bounded_actor_churn_program(program, fn))
                throw std::runtime_error("bounded actor churn failed native ownership admission");
            for (const auto& spawn : fn.actor_spawns) {
                const auto it = actor_types.find(spawn.actor_type);
                if (it == actor_types.end())
                    throw std::runtime_error("unknown actor type '" + spawn.actor_type + "'");
                if (references.count(spawn.name) || params.count(spawn.name))
                    throw std::runtime_error("duplicate actor reference '" + spawn.name + "'");
                references.emplace(spawn.name, it->second);
                if (!spawn.after_actor_effect) live_actors.insert(spawn.name);
            }
            if (std::any_of(fn.actor_spawns.begin(), fn.actor_spawns.end(),
                    [](const ActorSpawnBinding& spawn) { return spawn.after_actor_effect; }) &&
                    (!fn.ready_await_actor.empty() || !fn.done_await_actor.empty() ||
                     !fn.ready_future_name.empty() || !fn.locals.empty() ||
                     !fn.statements.empty() || !fn.source_tasks.empty() ||
                     !fn.future_pipelines.empty()))
                throw std::runtime_error("late actor spawn requires straight-line synchronous root actor bootstrap");
            if (!fn.ready_future_name.empty()) {
                // A Future<void> alias must be consumed once, cannot shadow
                // any live actor/parameter/local, and cannot be forged from
                // an arbitrary scalar or a different actor capability.
                if (fn.ready_await_actor != fn.ready_future_actor)
                    throw std::runtime_error(
                        "Future<void> readiness token must be awaited exactly once");
                if (params.count(fn.ready_future_name) ||
                        live_actors.count(fn.ready_future_name) ||
                        std::any_of(fn.locals.begin(), fn.locals.end(),
                            [&](const LocalBinding& item) {
                                return item.name == fn.ready_future_name;
                            }))
                    throw std::runtime_error(
                        "Future<void> readiness token shadows a live owner");
            }
            if (!fn.ready_await_actor.empty()) {
                /*
                 * First executable suspension is deliberately tiny: one actor
                 * capability, no scalar/class/array owner crossing suspension,
                 * no defer/guard CFG, and no generic Future<T> representation.
                 */
                // Resolve the HasFuture operand against a *live ActorRef*
                // before checking suspended locals. Otherwise a scalar with
                // the same spelling could surface only a local-frame error,
                // obscuring the admission boundary for non-awaitable values.
                if (!live_actors.count(fn.ready_await_actor))
                    throw std::runtime_error(
                        "await get_ready requires a live direct ActorRef receiver");
                const auto actor_witness = references.find(fn.ready_await_actor);
                if (actor_witness == references.end() ||
                        actor_witness->second == nullptr)
                    throw std::runtime_error(
                        "await get_ready requires a live direct ActorRef receiver");
                const bool token_form =
                    fn.ready_await_form == NativeAwaitForm::FutureValue;
                const NativeAwaitDescriptor candidate{
                    token_form ? NativeAwaitTargetKind::FutureVoid
                               : NativeAwaitTargetKind::ActorRef,
                    fn.ready_await_form,
                    actor_witness->second->name,
                    fn.ready_await_actor,
                    true, // resolved through the live ActorRef registry above
                    token_form && fn.ready_future_actor == fn.ready_await_actor,
                    token_form && !fn.ready_future_name.empty(),
                    token_form ? std::string_view{fn.ready_future_actor}
                               : std::string_view{}
                };
                const NativeAwaitResolution resolution =
                    resolve_native_has_future(candidate);
                if (resolution.abi != NativeAwaitAbi::SourceActorReadyControl ||
                        !resolution.returns_void ||
                        resolution.consumes_future_token != token_form)
                    throw std::runtime_error(
                        "native HasFuture await requires verified get_ready projection");
                if (fn.actor_spawns.size() != 1 || !fn.locals.empty())
                    throw std::runtime_error(
                        "await get_ready requires one source actor without suspended locals");
                /*
                 * The first vertical slice evaluates the final scalar result on
                 * the root continuation before trusted-main stop. Keep that
                 * movement observationally inert until stop itself can be
                 * lowered into nonblocking continuation cleanup.
                 */
                if (contains_callable_invocation(fn.result.get()))
                    throw std::runtime_error(
                        "await get_ready requires side-effect-free scalar return");
            }
            if (!fn.done_await_actor.empty()) {
                /*
                 * get_done is a physical-quiescence boundary. The opaque
                 * ActorRef stays runtime-owned until the root CONTROL
                 * continuation completes and trusted host reclamation runs.
                 */
                if (fn.actor_spawns.size() != 1 || !fn.locals.empty())
                    throw std::runtime_error(
                        "await get_done requires one source actor without suspended locals");
                if (!references.count(fn.done_await_actor))
                    throw std::runtime_error(
                        "await get_done requires a direct ActorRef receiver");
                if (contains_callable_invocation(fn.result.get()))
                    throw std::runtime_error(
                        "await get_done requires side-effect-free scalar return");
            }
            if (fn.async_source_i64) {
                const bool unary_stage =
                    fn.parameters.size() == 1 &&
                    fn.parameters.front().mode == Parameter::Mode::Value &&
                    fn.parameters.front().scalar_type == ScalarType::I64 &&
                    fn.parameters.front().class_name.empty() &&
                    fn.parameters.front().generic_type.empty() &&
                    fn.parameters.front().pending_type_alias.empty() &&
                    fn.parameters.front().sum_type.empty();
                if (fn.name == "main" || fn.exported ||
                        fn.parameters.size() > 1 ||
                        (fn.parameters.size() == 1 && !unary_stage) ||
                        fn.returns_void ||
                        fn.return_type != ScalarType::I64 ||
                        !fn.return_class.empty() || !fn.return_sum.empty() ||
                        !fn.generic_parameters.empty() ||
                        fn.has_declared_effects || !fn.locals.empty() ||
                        !fn.statements.empty() || !fn.early_returns.empty() ||
                        !fn.actor_spawns.empty() || !fn.actor_actions.empty() ||
                        !fn.actor_field_writes.empty() ||
                        !fn.source_tasks.empty() ||
                        !fn.future_pipelines.empty() ||
                        !fn.ready_await_actor.empty() ||
                        !fn.done_await_actor.empty() ||
                        fn.scalar_while || fn.caught_throw_value ||
                        !fn.result)
                    throw std::runtime_error(
                        "native async Future<int> v1 callable must be private, "
                        "capture-free, pure, and have zero args or one value int arg");
                const std::string* async_parameter =
                    unary_stage ? &fn.parameters.front().name : nullptr;
                if (!native_async_i64_tree(*fn.result, async_parameter))
                    throw std::runtime_error(
                        "native async Future<int> v1 body may reference only "
                        "its exact value-int parameter");
            }
            if (!fn.future_pipelines.empty()) {
                if (fn.name != "main" || !fn.parameters.empty() ||
                        fn.future_pipelines.size() != 1 ||
                        !fn.source_tasks.empty() ||
                        !fn.generic_parameters.empty() ||
                        fn.has_declared_effects ||
                        fn.scalar_while || fn.caught_throw_value ||
                        !fn.actor_spawns.empty() ||
                        !fn.actor_actions.empty() ||
                        !fn.actor_field_writes.empty() ||
                        !fn.ready_await_actor.empty() ||
                        !fn.done_await_actor.empty())
                    throw std::runtime_error(
                        "native Future<int> pipeline v1 requires one checked "
                        "pipeline in synchronous zero-argument main");
                const auto& pipeline = fn.future_pipelines.front();
                if (!pipeline.awaited || pipeline.stages.empty() ||
                        pipeline.plans.size() != pipeline.stages.size())
                    throw std::runtime_error(
                        "native Future<int> pipeline v1 requires one consumed "
                        "checked pipeline plan");
                if (fn.locals.empty() ||
                        fn.locals.front().future_await_name != pipeline.name)
                    throw std::runtime_error(
                        "native Future<int> pipeline await must be the first scalar local");
                if (std::any_of(
                        fn.locals.begin(), fn.locals.end(),
                        [&](const LocalBinding& local) {
                            return local.name == pipeline.name;
                        }))
                    throw std::runtime_error(
                        "source Future<int> binding cannot be shadowed by a scalar local");
                types::validate_future_pipeline_chain(pipeline.plans);
                for (const auto& plan : pipeline.plans)
                    types::validate_executable_future_pipeline_plan(plan);
            }
            if (!fn.source_tasks.empty()) {
                if (fn.name != "main" || !fn.parameters.empty() ||
                        fn.source_tasks.size() != 1 ||
                        !fn.generic_parameters.empty() ||
                        fn.has_declared_effects ||
                        fn.scalar_while ||
                        fn.caught_throw_value ||
                        !fn.actor_spawns.empty() ||
                        !fn.actor_actions.empty() ||
                        !fn.actor_field_writes.empty() ||
                        !fn.ready_await_actor.empty() ||
                        !fn.done_await_actor.empty())
                    throw std::runtime_error(
                        "native Task<int> v1 requires one capture-free Task in synchronous zero-argument main");
                const auto& task = fn.source_tasks.front();
                if (!task.awaited || !task.result ||
                        !native_capture_free_task_tree(*task.result))
                    throw std::runtime_error(
                        "native Task<int> v1 requires one consumed capture-free producer");
                const std::unordered_map<std::string, ScalarType> empty_variables;
                if (validate_scalar_expression(
                        *task.result, empty_variables, functions) !=
                        ScalarType::I64)
                    throw std::runtime_error(
                        "native Task<int> producer must return int");
                // Recheck the one permitted pure immutable caller tile
                // independently of parsing. Codegen starts the capture-free
                // producer before lowering locals in lexical order, so the
                // only admitted pre-await work is exactly one value-only int.
                const bool immediate_await =
                    !fn.locals.empty() &&
                    fn.locals.front().task_await_name == task.name;
                bool immutable_tile_then_await = false;
                if (fn.locals.size() >= 2) {
                    const auto& tile = fn.locals.front();
                    const auto& awaited = fn.locals[1];
                    immutable_tile_then_await =
                        awaited.task_await_name == task.name &&
                        tile.scalar_type == ScalarType::I64 &&
                        !tile.assignable &&
                        !tile.heap_owned &&
                        !tile.int_array &&
                        tile.initializer &&
                        native_capture_free_task_tree(*tile.initializer);
                }
                if (!immediate_await && !immutable_tile_then_await)
                    throw std::runtime_error(
                        "native Task<int> await must immediately follow the Task or one pure immutable int tile");
                if (std::any_of(
                        fn.locals.begin(), fn.locals.end(),
                        [&](const LocalBinding& local) {
                            return local.name == task.name;
                        }))
                    throw std::runtime_error(
                        "source Task<int> binding cannot be shadowed by a scalar local");
            }
            for (const auto& binding : fn.locals) {
                // Validate before publishing the name: reject self/forward reads.
                if (binding.int_array) {
                    // Construction was parsed as exactly new Array<int>().
                    // Its initializer is a trusted runtime operation, never
                    // a user-callable scalar or transferable class value.
                } else if (binding.new_class || binding.move_class) {
                    if (classes.count(binding.class_name) == 0)
                        throw std::runtime_error("unknown class '" + binding.class_name + "'");
                    if (binding.move_class && !params.count(binding.move_source))
                        throw std::runtime_error("unknown class move source '" + binding.move_source + "'");
                    if (binding.new_class) {
                        const auto cls = std::find_if(program.classes.begin(), program.classes.end(),
                            [&](const ClassDecl& c) { return c.name == binding.class_name; });
                        if (cls == program.classes.end())
                            throw std::runtime_error("unknown class constructor");
                        if (binding.constructor_arguments.size() != cls->constructor_parameters.size())
                            throw std::runtime_error("native class constructor argument arity mismatch for '" +
                                                     cls->name + "'");
                        for (std::size_t i = 0; i < binding.constructor_arguments.size(); ++i) {
                            const auto& arg = binding.constructor_arguments[i];
                            const auto* field = constructor_field(*cls, i);
                            if (field && field->int_array && arg->kind == Expression::Kind::Take &&
                                    arg->left && arg->left->kind == Expression::Kind::Variable) {
                                validate_expression(*arg, params, functions);
                                continue;
                            }
                            if (!native_constructor_scalar_tree(*arg))
                                throw std::runtime_error("native scalar constructor argument requires pure integer expression");
                            validate_expression(*arg, params, functions);
                        }
                    }
                } else if (!binding.task_await_name.empty()) {
                    const bool task_exists = std::any_of(
                        fn.source_tasks.begin(), fn.source_tasks.end(),
                        [&](const SourceTaskI64Binding& task) {
                            return task.name == binding.task_await_name &&
                                task.awaited;
                        });
                    if (!task_exists)
                        throw std::runtime_error(
                            "native Task<int> await lost producer provenance");
                } else if (!binding.future_await_name.empty()) {
                    const bool future_exists = std::any_of(
                        fn.future_pipelines.begin(), fn.future_pipelines.end(),
                        [&](const SourceFuturePipelineI64Binding& pipeline) {
                            return pipeline.name == binding.future_await_name &&
                                pipeline.awaited;
                        });
                    if (!future_exists)
                        throw std::runtime_error(
                            "native Future<int> await lost pipeline provenance");
                } else {
                    validate_expression(*binding.initializer, params, functions);
                }
                if (live_actors.count(binding.name))
                    throw std::runtime_error("scalar local shadows actor reference '" + binding.name + "'");
                if (!params.insert(binding.name).second) {
                    throw std::runtime_error("duplicate owned local '" + binding.name
                        + "' at byte " + std::to_string(binding.offset));
                }
            }
            using NameSet = std::unordered_set<std::string>;
            std::function<void(const Statement&, NameSet&)> check_statement_names;
            check_statement_names = [&](const Statement& stmt, NameSet& names) {
                if (stmt.kind == Statement::Kind::TelemetryLogInfo) {
                    if (stmt.expression || stmt.telemetry_operation.empty() ||
                        stmt.telemetry_operation.size() > 96)
                        throw std::runtime_error("unverified static native log site syntax");
                    return; // exactly one literal; no guest variable lookup
                }
                if (stmt.kind == Statement::Kind::UsingTelemetrySpan) {
                    if (names.count(stmt.receiver))
                        throw std::runtime_error(
                            "native telemetry scope aliases an existing lexical owner");
                    NameSet body = names;
                    for (const auto& action : stmt.then_statements)
                        check_statement_names(action, body);
                    return;
                }
                if (stmt.kind == Statement::Kind::ForIndex) {
                    validate_expression(*stmt.branch_local->initializer, names, functions);
                    NameSet body = names;
                    if (!body.insert(stmt.branch_local->name).second) throw std::runtime_error("native index loop shadows live owner");
                    validate_expression(*stmt.condition, body, functions); validate_expression(*stmt.loop_step, body, functions);
                    for (const auto& action : stmt.then_statements) check_statement_names(action, body);
                    return;
                }
                if (stmt.kind == Statement::Kind::Loop) {
                    NameSet body = names;
                    for (const auto& action : stmt.then_statements)
                        check_statement_names(action, body);
                    return;
                }
                if (stmt.kind == Statement::Kind::Break ||
                        stmt.kind == Statement::Kind::Continue) return;
                if (stmt.kind == Statement::Kind::Return) {
                    if (stmt.expression) validate_expression(*stmt.expression, names, functions);
                    return;
                }
                if (stmt.kind == Statement::Kind::ForEach) {
                    validate_expression(*stmt.expression, names, functions);
                    NameSet body = names;
                    if (!body.insert(stmt.branch_local->name).second)
                        throw std::runtime_error("native for-of element shadows a live owner");
                    for (const auto& action : stmt.then_statements) check_statement_names(action, body);
                    return;
                }
                if (stmt.kind == Statement::Kind::Conditional) {
                    if (stmt.condition) validate_expression(*stmt.condition, names, functions);
                    else {
                        validate_expression(*stmt.condition_lhs, names, functions);
                        validate_expression(*stmt.condition_rhs, names, functions);
                    }
                    NameSet then_names = names;
                    NameSet else_names = names;
                    for (const auto& action : stmt.then_statements)
                        check_statement_names(action, then_names);
                    for (const auto& action : stmt.else_statements)
                        check_statement_names(action, else_names);
                    // Neither arm's lexical locals escape into the parent scope.
                    return;
                }
                if (stmt.kind == Statement::Kind::ArrayCommitFilled) {
                    if (!names.count(stmt.receiver))
                        throw std::runtime_error("unknown array commit class receiver '" +
                            stmt.receiver + "'");
                    validate_expression(*stmt.array_commit_length, names, functions);
                    for (const auto& item : stmt.array_commit_values)
                        validate_expression(*item, names, functions);
                    return;
                }
                if (stmt.kind == Statement::Kind::ScopedLocal) {
                    const LocalBinding& local = *stmt.branch_local;
                    if (local.initializer) validate_expression(*local.initializer, names, functions);
                    if (!names.insert(local.name).second)
                        throw std::runtime_error("duplicate branch-local name '" +
                            local.name + "' at byte " + std::to_string(local.offset));
                    return;
                }
                if ((stmt.kind == Statement::Kind::FieldWrite ||
                        stmt.kind == Statement::Kind::ScalarWrite ||
                        (stmt.kind == Statement::Kind::Defer && !stmt.receiver.empty())) &&
                        !names.count(stmt.receiver))
                    throw std::runtime_error("unknown field receiver '" + stmt.receiver + "'");
                validate_expression(*stmt.expression, names, functions);
            };
            for (const auto& stmt : fn.statements)
                check_statement_names(stmt, params);
            // Validate effects in lexical order. In particular, a send after
            // stop must not pass by consulting the all-spawns reference map.
            std::unordered_set<std::string> not_yet_spawned;
            for (const auto& spawn : fn.actor_spawns)
                if (spawn.after_actor_effect) not_yet_spawned.insert(spawn.name);
            for (const auto& action : fn.actor_actions) {
                if (action.kind == ActorAction::Kind::Spawn) {
                    const auto& spawn = fn.actor_spawns.at(action.index);
                    if (!not_yet_spawned.erase(spawn.name) ||
                            !live_actors.insert(spawn.name).second)
                        throw std::runtime_error("invalid or repeated late actor spawn");
                    continue;
                }
                if (action.kind == ActorAction::Kind::Send) {
                    const auto& send = fn.actor_sends.at(action.index);
                    if (not_yet_spawned.count(send.reference))
                        throw std::runtime_error("actor message sent before spawn '" + send.reference + "'");
                    if (!references.count(send.reference))
                        throw std::runtime_error("unknown actor message receiver '" + send.reference + "'");
                    if (!live_actors.count(send.reference))
                        throw std::runtime_error("actor message sent after stop '" + send.reference + "'");
                    // Actor DATA is still a scalar i64 ABI. A native Array<T>
                    // owner is a bounded region handle, not an i64 message:
                    // passing it through the scalar send ABI would allow
                    // use-after-move, foreign-tenant aliasing and wrong drop.
                    // Reject explicitly before ownership authorization or IR.
                    const Expression* payload_place = send.payload.get();
                    if ((payload_place->kind == Expression::Kind::Take ||
                         payload_place->kind == Expression::Kind::Borrow ||
                         payload_place->kind == Expression::Kind::BorrowMut ||
                         payload_place->kind == Expression::Kind::Copy ||
                         payload_place->kind == Expression::Kind::Share) &&
                        payload_place->left)
                        payload_place = payload_place->left.get();
                    if (payload_place->kind == Expression::Kind::Variable) {
                        const auto local = std::find_if(fn.locals.begin(), fn.locals.end(),
                            [&](const LocalBinding& binding) {
                                return binding.name == payload_place->name && binding.int_array;
                            });
                        if (local != fn.locals.end())
                            throw std::runtime_error(
                                "native actor Array<T> DATA send requires typed owned-buffer "
                                "mailbox lowering; scalar i64 send forbidden");
                    }
                    validate_expression(*send.payload, params, functions);
                } else {
                    const auto& stop = fn.actor_stops.at(action.index);
                    if (!live_actors.erase(stop))
                        throw std::runtime_error("invalid or repeated actor stop '" + stop + "'");
                }
            }
            if (!not_yet_spawned.empty())
                throw std::runtime_error("missing late actor spawn action");
            if (!fn.done_await_actor.empty() && live_actors.count(fn.done_await_actor))
                throw std::runtime_error("await get_done requires stop before await");
            if (!live_actors.empty())
                throw std::runtime_error("actor reference must be stopped before return");
            if (fn.caught_throw_value) {
                // The thrown i64 expression and scoped defers see the original
                // lexical environment. Catch binding enters only on handler
                // admission, before checking the catch return expression.
                validate_expression(*fn.caught_throw_value, params, functions);
                for (const auto& defer : fn.caught_throw_defers)
                    check_statement_names(defer, params);
                if (!params.insert(fn.catch_binding).second)
                    throw std::runtime_error("duplicate caught throw binding '" +
                        fn.catch_binding + "'");
            }
            for (const auto& guard : fn.early_returns) {
                if (guard.condition) validate_expression(*guard.condition, params, functions);
                else {
                    validate_expression(*guard.lhs, params, functions);
                    validate_expression(*guard.rhs, params, functions);
                }
                validate_expression(*guard.result, params, functions);
            }
            if (fn.result) validate_expression(*fn.result, params, functions);

            // Independent scalar type pass. Name/arity validation above must
            // complete first so this pass never guesses through unresolved
            // symbols or accidentally turns a typing failure into binding.
            using TypeMap = std::unordered_map<std::string, ScalarType>;
            using AssignableMap = std::unordered_map<std::string, bool>;
            TypeMap scalar_types;
            AssignableMap scalar_assignable;

            // Local scalar inference is not a machine-word inference. Refuse
            // untagged handles and class/sum variables even though the backend
            // physically represents them with an i64. An explicit nominal
            // binding must retain the nominal type and ownership contract.
            std::function<void(const Expression&, std::size_t)> check_inferred_scalar_shape;
            check_inferred_scalar_shape = [&](const Expression& expr, std::size_t depth) {
                require_expression_depth(depth, expr);
                using K = Expression::Kind;
                if (expr.kind == K::SumConstruct || expr.kind == K::SumAccess ||
                        expr.kind == K::RecordConstruct || expr.kind == K::ArrayCall ||
                        expr.kind == K::Borrow || expr.kind == K::BorrowMut)
                    throw std::runtime_error(
                        "native inferred scalar cannot reinterpret a nominal/aggregate/borrow handle");
                if (expr.kind == K::Variable) {
                    for (const auto& source : fn.locals)
                        if (source.name == expr.name &&
                                (!source.sum_type.empty() || !source.class_name.empty() ||
                                 source.int_array || source.heap_owned))
                            throw std::runtime_error(
                                "native inferred scalar cannot erase owner/nominal type of '" +
                                expr.name + "'");
                    for (const auto& source : fn.parameters)
                        if (source.name == expr.name &&
                                (!source.sum_type.empty() || !source.class_name.empty()))
                            throw std::runtime_error(
                                "native inferred scalar cannot erase parameter nominal type");
                    for (const auto& spawn : fn.actor_spawns)
                        if (spawn.name == expr.name)
                            throw std::runtime_error(
                                "native inferred scalar cannot erase ActorRef identity");
                }
                if (expr.kind == K::Call) {
                    auto matched = std::find_if(program.functions.begin(),
                        program.functions.end(), [&](const Function& candidate) {
                            return candidate.name == expr.name &&
                                candidate.parameters.size() == expr.arguments.size();
                        });
                    if (matched == program.functions.end() || matched->returns_void ||
                            !matched->return_class.empty() || !matched->return_sum.empty())
                        throw std::runtime_error(
                            "native inferred scalar call lacks a proven scalar return");
                    // Inference concerns the scalar result. Named class
                    // operands of a projection are checked as loans by
                    // validate_i64_ownership, never coerced into scalars.
                    if (!expr.arguments.empty() &&
                            std::all_of(expr.argument_names.begin(), expr.argument_names.end(),
                                [](const std::string& label) { return label.empty(); }) &&
                            std::all_of(matched->parameters.begin(), matched->parameters.end(),
                                [](const Parameter& p) { return p.implicit_class_reader; })) {
                        for (const auto& arg : expr.arguments) {
                            const auto* place = arg.get();
                            if (place && place->kind == K::Borrow) place = place->left.get();
                            if (!place || place->kind != K::Variable)
                                throw std::runtime_error("E_BORROW_AMBIGUOUS: reader requires a named class owner");
                        }
                        return;
                    }
                }
                auto child = [&](const std::unique_ptr<Expression>& value) {
                    if (value) check_inferred_scalar_shape(*value, depth + 1);
                };
                child(expr.left); child(expr.right); child(expr.condition);
                child(expr.condition_lhs); child(expr.condition_rhs);
                child(expr.when_true); child(expr.when_false);
                for (const auto& arg : expr.arguments) child(arg);
            };

            auto class_scalars = [&](const std::string& owner, const std::string& type) {
                if (type.empty()) return;
                for (const auto& leaf : layouts.at(type).leaves) {
                    scalar_types.emplace(owner + "." + leaf.path, leaf.field->scalar_type);
                    if (leaf.field->int_array) scalar_types.emplace(owner + "." + leaf.path + ".$element", leaf.field->array_element_type);
                }
            };
            for (const auto& parameter : fn.parameters) class_scalars(parameter.name, parameter.class_name);
            for (const auto& binding : fn.locals) class_scalars(binding.name, binding.class_name);
            for (const auto& param : fn.parameters) {
                scalar_types.emplace(param.name, param.scalar_type);
                // Parameters are value bindings, not rebindable local slots.
                scalar_assignable.emplace(param.name, false);
            }

            std::function<void(const Expression&, std::size_t)> check_scalar_cast_sources;
            check_scalar_cast_sources = [&](const Expression& expr, std::size_t depth) {
                require_expression_depth(depth, expr);
                if (expr.kind == Expression::Kind::Cast)
                    check_inferred_scalar_shape(*expr.left, depth + 1);
                auto child = [&](const std::unique_ptr<Expression>& value) {
                    if (value) check_scalar_cast_sources(*value, depth + 1);
                };
                child(expr.left); child(expr.right); child(expr.condition);
                child(expr.condition_lhs); child(expr.condition_rhs);
                child(expr.when_true); child(expr.when_false);
                for (const auto& arg : expr.arguments) child(arg);
            };

            auto require_scalar = [&](const Expression& expr, ScalarType expected,
                                      const char* where, const TypeMap& env) {
                check_scalar_cast_sources(expr, 1);
                const ScalarType actual =
                    validate_scalar_expression(expr, env, functions);
                if (actual != expected)
                    throw std::runtime_error(std::string(where) + " requires " +
                        scalar_type_name(expected) + ", got " +
                        scalar_type_name(actual) + " at byte " +
                        std::to_string(expr.offset));
            };

            for (const auto& binding : fn.locals) {
                scalar_assignable.emplace(binding.name, binding.assignable);
                if (binding.int_array || binding.new_class || binding.move_class) {
                    if (binding.int_array && binding.initializer)
                        require_scalar(*binding.initializer, ScalarType::I64,
                            "native split array initializer", scalar_types);
                    scalar_types.emplace(binding.name, ScalarType::I64);
                    if (binding.int_array)
                        scalar_types.emplace(binding.name + ".$element", binding.array_element_type);
                    if (binding.new_class) {
                        const auto cls = std::find_if(program.classes.begin(), program.classes.end(),
                            [&](const ClassDecl& c) { return c.name == binding.class_name; });
                        for (std::size_t i = 0; i < binding.constructor_arguments.size(); ++i)
                            require_scalar(*binding.constructor_arguments[i],
                                cls->constructor_parameter_types.empty() ? ScalarType::I64 : cls->constructor_parameter_types.at(i),
                                "native class constructor argument", scalar_types);
                    }
                    continue;
                }
                if (!binding.task_await_name.empty() ||
                        !binding.future_await_name.empty()) {
                    if (binding.scalar_type != ScalarType::I64)
                        throw std::runtime_error(
                            !binding.task_await_name.empty()
                                ? "native Task<int> await result must bind int"
                                : "native Future<int> await result must bind int");
                    if (binding.initializer)
                        throw std::runtime_error(
                            "native async await result binding must not carry a scalar initializer");
                } else {
                    if (!binding.initializer)
                        throw std::runtime_error(
                            "native scalar local requires an initializer");
                    if (binding.inferred_scalar) {
                        check_scalar_cast_sources(*binding.initializer, 1);
                        check_inferred_scalar_shape(*binding.initializer, 1);
                        binding.scalar_type = validate_scalar_expression(
                            *binding.initializer, scalar_types, functions);
                    } else
                        require_scalar(*binding.initializer, binding.scalar_type,
                            "native scalar local initializer", scalar_types);
                }
                scalar_types.emplace(binding.name, binding.scalar_type);
            }

            using ScopedNominals = std::unordered_set<std::string>;
            std::function<void(const Statement&, TypeMap&, AssignableMap&, ScopedNominals&)> check_statement_types;
            check_statement_types = [&](const Statement& stmt, TypeMap& env, AssignableMap& assignable,
                                        ScopedNominals& nominals) {
                auto scoped_type = [&](const LocalBinding& local, TypeMap& scope,
                                       AssignableMap& permissions, ScopedNominals& scoped_nominals) {
                    if (local.int_array || local.heap_owned || !local.class_name.empty() || !local.sum_type.empty())
                        scoped_nominals.insert(local.name);
                    scope.emplace(local.name, local.scalar_type);
                    permissions.emplace(local.name, local.assignable);
                    if (local.int_array) scope.emplace(local.name + ".$element", local.array_element_type);
                    if (!local.class_name.empty()) for (const auto& leaf : layouts.at(local.class_name).leaves) {
                        scope.emplace(local.name + "." + leaf.path, leaf.field->scalar_type);
                        if (leaf.field->int_array) scope.emplace(local.name + "." + leaf.path + ".$element", leaf.field->array_element_type);
                    }
                };
                if (stmt.kind == Statement::Kind::UsingTelemetrySpan) {
                    TypeMap body = env; AssignableMap body_assignable = assignable;
                    ScopedNominals body_nominals = nominals;
                    for (const auto& action : stmt.then_statements)
                        check_statement_types(action, body, body_assignable, body_nominals);
                    return;
                }
                if (stmt.kind == Statement::Kind::ForIndex) {
                    require_scalar(*stmt.branch_local->initializer, ScalarType::I64, "index initializer", env);
                    TypeMap body = env; AssignableMap body_assignable = assignable;
                    ScopedNominals body_nominals = nominals;
                    scoped_type(*stmt.branch_local, body, body_assignable, body_nominals);
                    require_scalar(*stmt.condition, ScalarType::Bool, "index condition", body);
                    require_scalar(*stmt.loop_step, ScalarType::I64, "index update", body);
                    for (const auto& action : stmt.then_statements)
                        check_statement_types(action, body, body_assignable, body_nominals);
                    return;
                }
                if (stmt.kind == Statement::Kind::Loop) {
                    TypeMap body = env; AssignableMap body_assignable = assignable;
                    ScopedNominals body_nominals = nominals;
                    for (const auto& action : stmt.then_statements)
                        check_statement_types(action, body, body_assignable, body_nominals);
                    return;
                }
                if (stmt.kind == Statement::Kind::Break ||
                        stmt.kind == Statement::Kind::Continue) return;
                if (stmt.kind == Statement::Kind::Return) {
                    if (stmt.expression) require_scalar(*stmt.expression, fn.return_type, "structured return", env);
                    return;
                }
                if (stmt.kind == Statement::Kind::ForEach) {
                    (void)validate_scalar_expression(*stmt.expression, env, functions);
                    TypeMap body = env; AssignableMap body_assignable = assignable;
                    ScopedNominals body_nominals = nominals;
                    scoped_type(*stmt.branch_local, body, body_assignable, body_nominals);
                    for (const auto& action : stmt.then_statements)
                        check_statement_types(action, body, body_assignable, body_nominals);
                    return;
                }
                if (stmt.kind == Statement::Kind::Conditional) {
                    if (stmt.condition) {
                        require_scalar(*stmt.condition, ScalarType::Bool,
                            "native if condition", env);
                    } else {
                        require_scalar(*stmt.condition_lhs, ScalarType::I64,
                            "native if equality left operand", env);
                        require_scalar(*stmt.condition_rhs, ScalarType::I64,
                            "native if equality right operand", env);
                    }
                    TypeMap then_env = env;
                    TypeMap else_env = env;
                    AssignableMap then_assignable = assignable;
                    AssignableMap else_assignable = assignable;
                    ScopedNominals then_nominals = nominals, else_nominals = nominals;
                    for (const auto& action : stmt.then_statements)
                        check_statement_types(action, then_env, then_assignable, then_nominals);
                    for (const auto& action : stmt.else_statements)
                        check_statement_types(action, else_env, else_assignable, else_nominals);
                    return;
                }
                if (stmt.kind == Statement::Kind::ArrayCommitFilled) {
                    require_scalar(*stmt.array_commit_length, ScalarType::I64,
                        "native array commit length", env);
                    for (const auto& item : stmt.array_commit_values)
                        require_scalar(*item, ScalarType::I64,
                            "native array commit fill", env);
                    return;
                }
                if (stmt.kind == Statement::Kind::ScopedLocal) {
                    const LocalBinding& local = *stmt.branch_local;
                    if (local.initializer) {
                        if (local.inferred_scalar) {
                            check_scalar_cast_sources(*local.initializer, 1);
                            check_inferred_scalar_shape(*local.initializer, 1);
                            // Root inference already rejects owner/nominal handles.
                            // Ordered locals need the same check in their lexical scope.
                            const auto check_scope = [&](const auto& self, const Expression& expr) -> void {
                                if (expr.kind == Expression::Kind::Variable && nominals.count(expr.name))
                                    throw std::runtime_error("native inferred scalar cannot erase scoped nominal type of '" + expr.name + "'");
                                const auto child = [&](const auto& ptr) { if (ptr) self(self, *ptr); };
                                child(expr.left); child(expr.right); child(expr.condition);
                                child(expr.condition_lhs); child(expr.condition_rhs);
                                child(expr.when_true); child(expr.when_false);
                                for (const auto& arg : expr.arguments) child(arg);
                            };
                            check_scope(check_scope, *local.initializer);
                            local.scalar_type = validate_scalar_expression(
                                *local.initializer, env, functions);
                        } else
                            require_scalar(*local.initializer, local.scalar_type,
                                "native branch-local initializer", env);
                    }
                    scoped_type(local, env, assignable, nominals);
                    return;
                }
                if (stmt.kind == Statement::Kind::FieldWrite ||
                        (stmt.kind == Statement::Kind::Defer && !stmt.receiver.empty())) {
                    const auto target = env.find(stmt.receiver + "." + stmt.field);
                    require_scalar(*stmt.expression, target == env.end() ? ScalarType::I64 : target->second,
                        "native class field write", env);
                    return;
                }
                if (stmt.kind == Statement::Kind::ScalarWrite) {
                    const auto permission = assignable.find(stmt.receiver);
                    if (permission == assignable.end() || !permission->second)
                        throw std::runtime_error(
                            "E_IMMUTABLE_REBIND: cannot reassign immutable scalar local '" + stmt.receiver + "'");
                    require_scalar(*stmt.expression, env.at(stmt.receiver),
                        "native scalar assignment", env);
                    return;
                }
                if (stmt.static_defer_factory) {
                    if (stmt.kind != Statement::Kind::Defer || !stmt.expression ||
                            stmt.expression->kind != Expression::Kind::Call)
                        throw std::runtime_error("invalid static defer factory AST");
                    const auto& call = *stmt.expression;
                    const auto family = functions.find(call.name);
                    if (family == functions.end() || !family->second.count(call.arguments.size()))
                        throw std::runtime_error("native defer factory cleanup requires a resolved named void function");
                    const auto& signature = family->second.at(call.arguments.size());
                    if (!signature.returns_void || signature.async_source_i64 ||
                            !signature.generics.empty() ||
                            signature.parameter_is_scalar.size() != 1 ||
                            !signature.parameter_is_scalar.front())
                        throw std::runtime_error("native defer factory cleanup requires a synchronous scalar void function");
                }
                if (stmt.expression)
                    (void)validate_scalar_expression(*stmt.expression, env, functions);
            };
            ScopedNominals root_ordered_nominals;
            for (const auto& stmt : fn.statements)
                check_statement_types(stmt, scalar_types, scalar_assignable, root_ordered_nominals);

            for (const auto& action : fn.actor_actions) {
                if (action.kind == ActorAction::Kind::Send)
                    require_scalar(*fn.actor_sends.at(action.index).payload,
                        ScalarType::I64, "native actor message payload", scalar_types);
            }
            if (fn.caught_throw_value)
                require_scalar(*fn.caught_throw_value, ScalarType::I64,
                    "native thrown scalar", scalar_types);
            for (const auto& guard : fn.early_returns) {
                if (guard.condition) {
                    require_scalar(*guard.condition, ScalarType::Bool,
                        "native guarded return condition", scalar_types);
                } else {
                    require_scalar(*guard.lhs, ScalarType::I64,
                        "native return guard left operand", scalar_types);
                    require_scalar(*guard.rhs, ScalarType::I64,
                        "native return guard right operand", scalar_types);
                }
                require_scalar(*guard.result, fn.return_type,
                    "native guarded return", scalar_types);
            }
            if (fn.result && !fn.returns_void)
                require_scalar(*fn.result, fn.return_type,
                    "native function return", scalar_types);
        }
    }

    bool extension_slot_exists(const std::string& receiver,
                               const std::string& method,
                               std::size_t arity) const {
        const auto family = extension_methods_.find(receiver);
        if (family == extension_methods_.end()) return false;
        const auto member = family->second.find(method);
        return member != family->second.end() && member->second.count(arity) != 0;
    }

    bool extension_method_exists(const std::string& receiver,
                                 const std::string& method) const {
        const auto family = extension_methods_.find(receiver);
        return family != extension_methods_.end() &&
               family->second.count(method) != 0;
    }

    bool extension_name_exists(const std::string& method) const {
        for (const auto& family : extension_methods_)
            if (family.second.count(method) != 0) return true;
        return false;
    }

    using AliasBindings = std::unordered_map<std::string, std::string>;

    void lower_extension_expression(std::unique_ptr<Expression>& slot,
                                    const AliasBindings& aliases) const {
        if (!slot) return;
        Expression& expr = *slot;
        lower_extension_expression(expr.left, aliases);
        lower_extension_expression(expr.right, aliases);
        lower_extension_expression(expr.condition, aliases);
        lower_extension_expression(expr.condition_lhs, aliases);
        lower_extension_expression(expr.condition_rhs, aliases);
        lower_extension_expression(expr.when_true, aliases);
        lower_extension_expression(expr.when_false, aliases);
        for (auto& argument : expr.arguments)
            lower_extension_expression(argument, aliases);

        if (expr.kind != Expression::Kind::ArrayCall || !expr.left ||
                expr.left->kind != Expression::Kind::Variable)
            return;

        const std::size_t explicit_arity = expr.arguments.size();
        const auto receiver_binding = aliases.find(expr.left->name);
        const bool receiver_is_named_alias =
                receiver_binding != aliases.end() && receiver_binding->second != "$raw$";
        if (receiver_is_named_alias &&
                extension_slot_exists(receiver_binding->second, expr.name,
                                      explicit_arity)) {
            auto call = make_expression(Expression::Kind::Call, expr.offset);
            call->name = extension_function_name(receiver_binding->second, expr.name);
            call->arguments.reserve(explicit_arity + 1);
            call->argument_names.reserve(explicit_arity + 1);
            call->arguments.push_back(std::move(expr.left));
            call->argument_names.emplace_back();
            for (auto& argument : expr.arguments)
                call->arguments.push_back(std::move(argument));
            if (expr.argument_names.empty()) {
                for (std::size_t i = 0; i < explicit_arity; ++i)
                    call->argument_names.emplace_back();
            } else {
                for (auto& name : expr.argument_names)
                    call->argument_names.push_back(std::move(name));
            }
            slot = std::move(call);
            return;
        }

        if (receiver_binding != aliases.end()) {
            const std::string actual = receiver_binding->second == "$raw$"
                ? "<raw-scalar>" : receiver_binding->second;
            if (receiver_is_named_alias &&
                    extension_method_exists(receiver_binding->second, expr.name)) {
                throw std::runtime_error(
                    "EXTENSION_ARITY_MISMATCH: method '" + expr.name +
                    "' exists for receiver alias '" + actual +
                    "' but not at explicit arity " +
                    std::to_string(explicit_arity) + " at byte " +
                    std::to_string(expr.offset));
            }
            if (extension_name_exists(expr.name)) {
                throw std::runtime_error(
                    "EXTENSION_RECEIVER_MISMATCH: method '" + expr.name +
                    "' is not defined for receiver alias '" + actual +
                    "' at byte " + std::to_string(expr.offset));
            }
        }
    }

    void lower_extension_statements(std::vector<Statement>& statements,
                                    AliasBindings aliases) const {
        for (auto& statement : statements) {
            lower_extension_expression(statement.expression, aliases);
            lower_extension_expression(statement.condition, aliases);
            lower_extension_expression(statement.condition_lhs, aliases);
            lower_extension_expression(statement.condition_rhs, aliases);
            lower_extension_expression(statement.array_commit_length, aliases);
            for (auto& item : statement.array_commit_values)
                lower_extension_expression(item, aliases);
            if (statement.branch_local) {
                lower_extension_expression(statement.branch_local->initializer, aliases);
                if (!statement.branch_local->pending_type_alias.empty()) {
                    aliases[statement.branch_local->name] =
                        statement.branch_local->pending_type_alias;
                } else if (!statement.branch_local->int_array &&
                           statement.branch_local->class_name.empty()) {
                    aliases[statement.branch_local->name] = "$raw$";
                }
            }
            if (!statement.then_statements.empty())
                lower_extension_statements(statement.then_statements, aliases);
            if (!statement.else_statements.empty())
                lower_extension_statements(statement.else_statements, aliases);
        }
    }

    void lower_extension_calls(Program& program) const {
        for (auto& fn : program.functions) {
            AliasBindings aliases;
            for (const auto& parameter : fn.parameters) {
                if (!parameter.pending_type_alias.empty()) {
                    aliases[parameter.name] = parameter.pending_type_alias;
                } else if (parameter.class_name.empty()) {
                    // Generic/scalar parameters have no named alias identity.
                    aliases[parameter.name] = "$raw$";
                }
            }
            for (auto& local : fn.locals) {
                for (auto& ctor : local.constructor_arguments)
                    lower_extension_expression(ctor, aliases);
                lower_extension_expression(local.initializer, aliases);
                if (!local.pending_type_alias.empty()) {
                    aliases[local.name] = local.pending_type_alias;
                } else if (!local.int_array && local.class_name.empty()) {
                    aliases[local.name] = "$raw$";
                }
            }
            lower_extension_statements(fn.statements, aliases);
            for (auto& guard : fn.early_returns) {
                lower_extension_expression(guard.condition, aliases);
                lower_extension_expression(guard.lhs, aliases);
                lower_extension_expression(guard.rhs, aliases);
                lower_extension_expression(guard.result, aliases);
            }
            for (auto& send : fn.actor_sends)
                lower_extension_expression(send.payload, aliases);
            for (auto& write : fn.actor_field_writes)
                lower_extension_expression(write.expression, aliases);
            lower_extension_expression(fn.caught_throw_value, aliases);
            for (auto& deferred : fn.caught_throw_defers)
                lower_extension_expression(deferred.expression, aliases);
            lower_extension_expression(fn.result, aliases);
        }
    }

    bool alias_requires_constraint_validation(const std::string& name) const {
        std::unordered_set<std::string> seen;
        std::string current = name;
        for (std::size_t depth = 0; depth < 129; ++depth) {
            if (constrained_aliases_.count(current)) return true;
            if (!seen.insert(current).second) return false;
            const auto target = scalar_alias_targets_.find(current);
            if (target == scalar_alias_targets_.end()) return false;
            current = target->second;
            if (current == "int" || current == "bool") return false;
        }
        return false;
    }

    void resolve_alias_uses(Program& program) const {
        auto reject_unvalidated_runtime_alias = [&](const std::string& name) {
            if (alias_requires_constraint_validation(name)) {
                throw std::runtime_error(
                    "CONSTRAINT_VALIDATION_BRIDGE_REQUIRED: constrained alias chain from '" +
                    name + "' cannot enter a runtime value path before checked provenance");
            }
        };
        // Complete type aliases in trait/interface signatures never create
        // executable instances, but require validated scalar ABI types.
        for (auto& declaration : program.type_only_declarations) {
            if (declaration.kind == TypeOnlyDecl::Kind::Alias) continue;
            for (auto& member : declaration.methods) {
                for (auto& parameter_type : member.parameter_types) {
                    if (parameter_type != "int" && parameter_type != "bool") {
                        const std::string name = parameter_type;
                        if (alias_requires_constraint_validation(name)) {
                            throw std::runtime_error(
                                "CONSTRAINT_TYPE_ONLY_SIGNATURE_BRIDGE_REQUIRED: constrained alias '" +
                                name + "' cannot be erased in trait/interface parameter metadata");
                        }
                        parameter_type = resolve_scalar_alias(name) == ScalarType::Bool
                            ? "bool" : "int";
                    }
                }
                if (member.return_type != "int" &&
                        member.return_type != "bool" && member.return_type != "void") {
                    const std::string name = member.return_type;
                    if (alias_requires_constraint_validation(name)) {
                        throw std::runtime_error(
                            "CONSTRAINT_TYPE_ONLY_SIGNATURE_BRIDGE_REQUIRED: constrained alias '" +
                            name + "' cannot be erased in trait/interface return metadata");
                    }
                    member.return_type = resolve_scalar_alias(name) == ScalarType::Bool
                        ? "bool" : "int";
                }
            }
        }
        std::function<void(Statement&)> check_statement = [&](Statement& stmt) {
            if (stmt.branch_local && !stmt.branch_local->pending_type_alias.empty()) {
                reject_unvalidated_runtime_alias(stmt.branch_local->pending_type_alias);
                stmt.branch_local->scalar_type = resolve_scalar_alias(
                    stmt.branch_local->pending_type_alias);
                stmt.branch_local->pending_type_alias.clear();
            }
            for (auto& child : stmt.then_statements) check_statement(child);
            for (auto& child : stmt.else_statements) check_statement(child);
        };
        for (auto& fn : program.functions) {
            for (auto& param : fn.parameters) {
                if (param.pending_type_alias.empty()) continue;
                reject_unvalidated_runtime_alias(param.pending_type_alias);
                param.scalar_type = resolve_scalar_alias(param.pending_type_alias);
                param.pending_type_alias.clear();
                if (param.scalar_type == ScalarType::Bool &&
                        param.mode != Parameter::Mode::Value)
                    throw std::runtime_error("native bool borrow ABI is not yet admitted;"
                                             " scalar alias cannot bypass value-only bool");
            }
            if (!fn.pending_return_type_alias.empty()) {
                reject_unvalidated_runtime_alias(fn.pending_return_type_alias);
                fn.return_type = resolve_scalar_alias(fn.pending_return_type_alias);
                fn.pending_return_type_alias.clear();
            }
            for (auto& local : fn.locals) {
                if (local.pending_type_alias.empty()) continue;
                reject_unvalidated_runtime_alias(local.pending_type_alias);
                local.scalar_type = resolve_scalar_alias(local.pending_type_alias);
                local.pending_type_alias.clear();
                if (local.heap_owned && local.scalar_type == ScalarType::Bool)
                    throw std::runtime_error("native owned bool region lowering is not admitted");
            }
            for (auto& statement : fn.statements) check_statement(statement);
        }
    }

    static void validate_type_only_declarations(const Program& program) {
        using TypeKind = TypeOnlyDecl::Kind;
        std::unordered_map<std::string, std::size_t> declarations;
        for (std::size_t i = 0; i < program.type_only_declarations.size(); ++i) {
            const auto& decl = program.type_only_declarations[i];
            // Both 'declare type' and 'define type' produce an identical,
            // completed alias. Neither introduces a promise or an extra slot.
            if (!declarations.emplace(decl.name, i).second)
                throw std::runtime_error("TYPE_DECL_NAME_COLLISION: duplicate type-only declaration '"
                                         + decl.name + "'");
        }
        // Validate the complete catalog, including unused aliases
        // and completed aliases that target other completed definitions.
        // Native aliases are transparent i64/bool spellings, never
        // nominal class layouts, trait objects, or runtime constructors.
        std::vector<unsigned char> alias_state(program.type_only_declarations.size(), 0);
        std::function<ScalarType(std::size_t, std::size_t)> resolve_alias =
                [&](std::size_t index, std::size_t depth) -> ScalarType {
            const auto& decl = program.type_only_declarations[index];
            if (decl.kind != TypeKind::Alias)
                throw std::runtime_error("TYPE_ALIAS_KIND_MISMATCH: non-alias scalar target '"
                                         + decl.name + "'");
            if (alias_state[index] == 1)
                throw std::runtime_error("TYPE_ALIAS_CYCLE: cyclic type alias '" + decl.name + "'");
            if (depth > 128)
                throw std::runtime_error("TYPE_ALIAS_DEPTH_BUDGET: maximum alias depth is 128");
            if (decl.alias_target == "int") return ScalarType::I64;
            if (decl.alias_target == "bool") return ScalarType::Bool;
            auto target = declarations.find(decl.alias_target);
            if (target == declarations.end())
                throw std::runtime_error("TYPE_ALIAS_UNKNOWN_TARGET: '" + decl.name +
                                         "' names missing type '" + decl.alias_target + "'");
            const auto& parent = program.type_only_declarations[target->second];
            if (parent.kind != TypeKind::Alias)
                throw std::runtime_error("TYPE_ALIAS_KIND_MISMATCH: alias '" + decl.name +
                                         "' cannot refer to trait/interface '" + parent.name + "'");
            alias_state[index] = 1;
            ScalarType resolved = resolve_alias(target->second, depth + 1);
            alias_state[index] = 2;
            return resolved;
        };
        for (std::size_t i = 0; i < program.type_only_declarations.size(); ++i) {
            if (program.type_only_declarations[i].kind == TypeKind::Alias &&
                    alias_state[i] == 0)
                (void)resolve_alias(i, 1);
        }
        for (const auto& cls : program.classes) {
            if (declarations.count(cls.name))
                throw std::runtime_error("TYPE_DECL_NAME_COLLISION: class '" + cls.name
                                         + "' collides with a type-only declaration");
        }
        for (const auto& actor : program.actors) {
            if (declarations.count(actor.name))
                throw std::runtime_error("TYPE_DECL_NAME_COLLISION: actor '" + actor.name
                                         + "' collides with a type-only declaration");
        }
        for (const auto& contract : program.contracts) {
            if (declarations.count(contract.name))
                throw std::runtime_error("TYPE_DECL_NAME_COLLISION: contract '" + contract.name
                                         + "' collides with a type-only declaration");
        }
        // Reject missing parents, interface/trait kind laundering and cycles
        // before the LLVM backend sees any type metadata.
        std::vector<unsigned char> state(program.type_only_declarations.size(), 0);
        std::function<void(std::size_t, std::size_t)> visit =
                [&](std::size_t index, std::size_t depth) {
            if (state[index] == 2) return;
            if (state[index] == 1)
                throw std::runtime_error("TYPE_PARENT_CYCLE: cycle in trait/interface inheritance");
            if (depth > 128)
                throw std::runtime_error("TYPE_PARENT_DEPTH_BUDGET: maximum inheritance depth is 128");
            state[index] = 1;
            const auto& decl = program.type_only_declarations[index];
            for (const auto& parent : decl.parents) {
                auto found = declarations.find(parent);
                if (found == declarations.end())
                    throw std::runtime_error("TYPE_PARENT_UNKNOWN: '" + decl.name +
                                             "' extends unknown type '" + parent + "'");
                const auto& inherited = program.type_only_declarations[found->second];
                if (inherited.kind != decl.kind ||
                        inherited.kind == TypeKind::Alias)
                    throw std::runtime_error("TYPE_PARENT_KIND_MISMATCH: '" + decl.name +
                                             "' cannot extend a different type-only kind '" +
                                             parent + "'");
                visit(found->second, depth + 1);
            }
            state[index] = 2;
        };
        for (std::size_t i = 0; i < program.type_only_declarations.size(); ++i)
            visit(i, 1);
    }



    void reject_unlowered_gpu_actor() {
        if (token_.text == "gpu" && peek_next().text == "actor") {
            throw std::runtime_error(
                "GPU_ACTOR_MIR_UNSUPPORTED: native GPU actor requires typed "
                "sealed-state ownership, bounded GPU mailbox scheduling, "
                "supervisor CONTROL and physical device lowering; "
                "no implicit CPU fallback at byte "
                + std::to_string(token_.offset));
        }
    }

    // 'with' is contextual: preserve ordinary identifiers such as with(x).
    // Inspect actual lexer tokens rather than strings/comments/substrings.
    // No LLVM IR may be emitted until typed field-wise copy/move, drop plans,
    // borrow exclusion and AOT layout reconstruction have been implemented.
    void reject_unlowered_with_update() const {
        if (token_.kind == Kind::Identifier && token_.text == "with"
                && peek_next().text == "{") {
            throw std::runtime_error(
                "WITH_BACKEND_UNSUPPORTED: immutable with field reconstruction "
                "requires checked rt copy/take ownership, typed native layout, "
                "field-wise drop and LLVM AOT lowering at byte "
                + std::to_string(token_.offset));
        }
    }
    void advance(bool at_spawn_close = false) {
        last_token_end_ = token_.offset + token_.text.size();
        token_ = lexer_.next();
        // The opt-in pointer grammar authenticates its entire token stream,
        // including the exact Point constructor attachment; ordinary source
        // keeps the independent unlowered-with reconstruction denial.
        if (!at_spawn_close && !experimental_pointer_int_aot_) reject_unlowered_with_update();
    }
    void reject_unlowered_rt_fail() const {
        if (token_.kind == Kind::Identifier && token_.text == "fail") {
            fail("native rt fail requires verified exceptional unwind and cleanup lowering");
        }
    }
    [[noreturn]] void fail(const std::string& reason) const {
        if (token_.text == "gpu" || token_.text == "cpu" || token_.text == "quantum") {
            const char* domain = token_.text == "cpu"
                    ? "native cpu execution block boundary unsupported: "
                    : "native gpu/quantum boundary unsupported: ";
            throw std::runtime_error(std::string(domain)
                    + "validated effects, ownership, host/device lowering and explicit "
                    "backend admission required; nested cpu/gpu blocks cannot "
                    "silently execute on the host; no implicit CPU fallback at byte "
                    + std::to_string(token_.offset));
        }
        if (token_.text == "throw" || token_.text == "raise" ||
            token_.text == "panic" || token_.text == "recover") {
            throw std::runtime_error(
                "native exceptional-control boundary unsupported: "
                "typed unwind, defer/finally, recover and supervisor lowering required"
                " at byte " + std::to_string(token_.offset));
        }
        if (token_.text == "nb") {
            Lexer lookahead = lexer_;
            const Token next = lookahead.next();
            if (next.text == "cpu" || next.text == "gpu")
                throw std::runtime_error(
                    "native nb execution-region graph lowering unsupported: "
                    "async suspension, ownership and nonparking actor continuations "
                    "required at byte " + std::to_string(token_.offset));
        }
        // Syntactic admission is a safety boundary: rejecting actor/channel
        // keywords also means no unverified borrowed reference can enter a
        // suspended/native execution frame or deferred callback.
        if (token_.text == "select" || token_.text == "nb-select" ||
            token_.text == "readch" || token_.text == "writech" ||
            token_.text == "nb" ||
            token_.text == "do" || token_.text == "await" ||
            token_.text == "yield" || token_.text == "cooperate") {
            throw std::runtime_error(
                "native async/channel/select boundary unsupported: "
                "suspension-aware borrow checking and cancellation/actor lowering required"
                " at byte " + std::to_string(token_.offset));
        }
        throw std::runtime_error(reason + " at byte " + std::to_string(token_.offset));
    }

    std::unordered_map<std::string, ForwardType> forwards_;
    std::unordered_map<std::string, std::string> actor_forwards_;
    std::unordered_map<std::string, ScalarAlias> defined_type_aliases_;
    std::unordered_map<std::string, QuantityUnit> quantity_dimensions_;
    std::unordered_map<std::string, QuantityUnit> quantity_units_;
    std::unordered_set<std::string> quantity_canonical_units_;
    std::unordered_map<std::string, RefinedQuantity> refinement_aliases_;
    std::unordered_map<std::string, RefinedQuantity> verified_locals_;
    std::unordered_map<std::string, std::unordered_set<std::string>> verified_upper_bounds_;
    std::unordered_map<std::string, VerifiedFunction> verified_functions_;
    bool verified_callable_ = false;
    std::unordered_map<std::string,std::string> strict_slots_;
    std::unordered_map<std::string,std::vector<std::pair<std::string,VerifiedI64Range>>> strict_arrays_;
    bool strict_i64_ = false;
    std::string_view source_;
    Lexer lexer_;
    Token token_;
    std::size_t unsafe_base_offset_ = 0;
    std::size_t last_token_end_ = 0;
    std::unordered_set<std::string> module_names_;
    std::unordered_map<std::string, MacroKind> macros_;
    std::size_t macro_expansions_ = 0;
    std::unordered_set<std::string> function_import_names_;
    std::string method_scope_;
    std::unordered_set<std::string> class_receivers_;
    std::unordered_set<std::string> box_receivers_;
    std::unordered_map<std::string, std::string> class_literal_locals_;
    std::unordered_map<std::string,
        std::unordered_map<std::string, ScalarType>> public_class_fields_;
    std::vector<Function> methods_;
    std::vector<Function> value_arm_helpers_;
    std::vector<Function> tuple_pattern_helpers_;
    std::vector<Function> leading_scalar_helpers_;
    std::vector<Function> closed_nullary_helpers_;
    std::size_t tuple_pattern_depth_ = 0;
    bool experimental_owned_int_;
    bool experimental_rt_scalar_loop_;
    // 0 preserves legacy syntax, 1/2 require explicit backend version selection.
    int language_version_ = 0;
    // Restricted host-only AST pass, never set by the ordinary CLI parser.
    bool verified_namespace_metadata_only_ = false;
    bool experimental_pointer_int_aot_ = false;
    bool relative_import_unit_ = false;
    bool legacy_source_ = false;
    // Type-only declarations retain source alias identity until checked
    // catalog validation and extension-call rewriting complete.
    bool boolean_alias_used_ = false;
    bool boolean_nominal_seen_ = false;
    std::unordered_map<std::string, std::string> scalar_alias_targets_;
    std::unordered_set<std::string> type_only_nominals_;
    std::unordered_set<std::string> constrained_aliases_;
    std::unordered_map<std::string,
        std::unordered_map<std::string, std::unordered_set<std::size_t>>> extension_methods_;
    std::unordered_set<std::string> extension_public_slots_;
    bool extension_header_active_ = false;
    bool external_class_receiver_active_ = false;
    bool external_class_receiver_mutable_ = false;
    // Inside a native actor on_message body: `self.field` names the actor field.
    bool actor_handler_active_ = false;
    bool native_iterator_projection_ = false;
    bool continuation_join_required_ = false;
    bool continuation_join_seen_ = false;
    std::string continuation_gate_;
    std::string extension_receiver_alias_;
    std::string extension_method_name_;
    std::size_t extension_offset_ = 0;
    bool actor_threads_enum_seen_ = false;
    std::size_t macro_const_parse_depth_ = 0;
    std::size_t expression_depth_ = 0;
    std::size_t conditional_depth_ = 0;
};

void resolve_future_pipeline_contracts(Program& program) {
    auto exact = [&](const std::string& name, std::size_t arity) -> Function& {
        Function* found = nullptr;
        for (auto& candidate : program.functions) {
            if (candidate.name != name || candidate.parameters.size() != arity)
                continue;
            if (found)
                throw std::runtime_error(
                    "Future pipeline callable is ambiguous by name/arity '" +
                    name + "'");
            found = &candidate;
        }
        if (!found)
            throw std::runtime_error(
                "Future pipeline references unknown callable '" + name + "'");
        return *found;
    };

    auto scalar_type = [] {
        types::AutoType type;
        type.kind = types::AutoTypeKind::Scalar;
        return type;
    };

    for (auto& producer : program.functions) {
        if (!producer.async_source_i64) continue;
        const bool unary_stage =
            producer.parameters.size() == 1 &&
            producer.parameters.front().mode == Parameter::Mode::Value &&
            producer.parameters.front().scalar_type == ScalarType::I64 &&
            producer.parameters.front().class_name.empty() &&
            producer.parameters.front().generic_type.empty() &&
            producer.parameters.front().pending_type_alias.empty() &&
            producer.parameters.front().sum_type.empty();
        if (producer.parameters.size() > 1 ||
                (producer.parameters.size() == 1 && !unary_stage) ||
                producer.returns_void ||
                producer.return_type != ScalarType::I64 ||
                !producer.return_class.empty() || !producer.return_sum.empty() ||
                !producer.generic_parameters.empty() ||
                producer.has_declared_effects || !producer.locals.empty() ||
                !producer.statements.empty() || !producer.early_returns.empty() ||
                !producer.actor_spawns.empty() || !producer.actor_actions.empty() ||
                !producer.actor_field_writes.empty() ||
                !producer.source_tasks.empty() ||
                !producer.future_pipelines.empty() ||
                !producer.ready_await_actor.empty() ||
                !producer.done_await_actor.empty() ||
                producer.scalar_while || producer.caught_throw_value ||
                !producer.result)
            throw std::runtime_error(
                "native async Future<int> v1 callable must be capture-free, "
                "pure and have zero args or one value int arg");
        const std::string* async_parameter =
            unary_stage ? &producer.parameters.front().name : nullptr;
        if (!native_async_i64_tree(*producer.result, async_parameter))
            throw std::runtime_error(
                "native async Future<int> v1 body may reference only "
                "its exact value-int parameter");
    }

    for (auto& owner : program.functions) {
        for (auto& pipeline : owner.future_pipelines) {
            if (!pipeline.root_consumed)
                throw std::runtime_error(
                    "native Future<int> pipeline v1 execution requires an explicit rt take root");
            Function& producer = exact(pipeline.producer_function, 0);
            if (!producer.async_source_i64)
                throw std::runtime_error(
                    "Future<int> pipeline root must be an exact async fnc producer");

            pipeline.plans.clear();
            pipeline.plans.reserve(pipeline.stages.size());
            FunctionEffects prior = producer.declared_effects;
            for (std::size_t i = 0; i < pipeline.stages.size(); ++i) {
                Function& stage = exact(pipeline.stages[i], 1);
                const Parameter& parameter = stage.parameters.front();
                if (parameter.mode != Parameter::Mode::Value ||
                        parameter.scalar_type != ScalarType::I64 ||
                        !parameter.class_name.empty() ||
                        !parameter.generic_type.empty() ||
                        !parameter.sum_type.empty() ||
                        stage.returns_void ||
                        stage.return_type != ScalarType::I64 ||
                        !stage.return_class.empty() || !stage.return_sum.empty() ||
                        !stage.generic_parameters.empty() ||
                        stage.has_declared_effects ||
                        !stage.locals.empty() || !stage.statements.empty() ||
                        !stage.early_returns.empty() ||
                        !stage.actor_spawns.empty() ||
                        !stage.actor_actions.empty() ||
                        !stage.actor_field_writes.empty() ||
                        !stage.source_tasks.empty() ||
                        !stage.future_pipelines.empty() ||
                        !stage.ready_await_actor.empty() ||
                        !stage.done_await_actor.empty() ||
                        stage.scalar_while || stage.caught_throw_value ||
                        !stage.result ||
                        !native_pure_scalar_tree(*stage.result))
                    throw std::runtime_error(
                        "native Future<int> pipeline stage v1 requires one pure "
                        "int -> int callable with no captures/effects");

                types::FuturePipelinePlan plan;
                plan.declaration_identity =
                    static_cast<std::uint64_t>(stage.offset) + 1u;
                plan.pipeline_node_identity =
                    (static_cast<std::uint64_t>(pipeline.offset) + 1u) * 257u +
                    static_cast<std::uint64_t>(i) + 1u;
                plan.input_type = scalar_type();
                plan.output_type = scalar_type();
                plan.prior_effects = prior;
                plan.stage_effects = stage.declared_effects;
                plan.cumulative_effects =
                    prior.united(stage.declared_effects);
                plan.effect_provenance =
                    types::PipelineEffectProvenance::CompleteStatic;
                plan.input_ownership = i == 0
                    ? types::pipeline_root_ownership(pipeline.root_consumed)
                    : types::pipeline_internal_ownership();
                plan.root_stage = i == 0;
                if (stage.async_source_i64) {
                    // An async stage returns Future<int>. The value-pipeline
                    // operator is not an explicit flatten operation, so its
                    // result type must remain Future<Future<int>>. This scalar
                    // v1 pipeline has no nested-Future representation yet;
                    // reject rather than fusing away the wrapper.
                    throw std::runtime_error(
                        "async Future pipeline stage returns Future<int>; implicit |> Future flattening is forbidden; explicit flatten/flat_map lowering is required");
                }
                types::validate_executable_future_pipeline_plan(plan);
                prior = plan.cumulative_effects;
                pipeline.plans.push_back(std::move(plan));
            }
            types::validate_future_pipeline_chain(pipeline.plans);

            // Type/shape checking stages plans only. Executable authority is
            // admitted by OwnershipChecker after the complete ownership pass.
        }
    }
}

// Nominal Mutex<T> constructor admission in the canonical native lexer.
// The compiler has no proven nonparking MutexLease runtime. Do NOT reinterpret
// this as a plain scalar-call/struct constructor or emit LLVM for either form.
// Lexer::next() excludes comments and quoted literals from this check.
void reject_unlowered_mutex_constructor(std::string_view source,
                                       bool experimental_pointer_int_aot) {
    Lexer scan(source, /*unsafe_base_offset=*/0, experimental_pointer_int_aot);
    Token preceding{Kind::End, {}, 0};
    bool expect_angle = false;
    bool within_generic = false;
    bool finished_generic = false;
    bool owner_has_new = false;
    std::size_t depth = 0;
    std::size_t origin = 0;
    for (auto token = scan.next(); token.kind != Kind::End; token = scan.next()) {
        if (expect_angle) {
            expect_angle = false;
            if (token.text == "<") { within_generic = true; depth = 1; continue; }
        } else if (within_generic) {
            if (token.text == "<") {
                if (++depth > 128) throw std::runtime_error(
                    "native Mutex<T> generic nesting limit exceeded");
            } else if (token.text == ">") {
                if (--depth == 0) { within_generic = false; finished_generic = true; }
            }
            continue;
        } else if (finished_generic) {
            finished_generic = false;
            if (token.text == "(") {
                if (!owner_has_new) throw std::runtime_error(
                    "E_NEW_REQUIRED: Mutex<T> is a resource class; use new Mutex<T>(value) at byte "
                    + std::to_string(origin));
                throw std::runtime_error(
                    "E_LOCK_UNSUPPORTED: native LLVM lacks MutexLease/TenantVM scheduler lowering at byte "
                    + std::to_string(origin));
            }
        }
        if (token.kind == Kind::Identifier && token.text == "Mutex") {
            owner_has_new = preceding.text == "new";
            origin = token.offset;
            expect_angle = true;
        }
        preceding = token;
    }
}

// The general lexer continues rejecting Channel<int>. Only the exact
// standalone root header can reach the closed task-scope parser.
bool native_continuation_ahead(std::string_view source) {
    Lexer scan(source, 0, false, ChannelLexing::Probe);
    auto matches = [](Token token, std::string_view word) {
        return (token.kind == Kind::Identifier || token.kind == Kind::Symbol) && token.text == word;
    };
    const bool exported = matches(scan.next(), "pub");
    if (!exported) scan = Lexer(source, 0, false, ChannelLexing::Probe);
    const auto effect = scan.next();
    if (matches(effect, "async"))
        return matches(scan.next(), "gen") && matches(scan.next(), "*");
    if (!exported || !matches(effect, "suspends")) return false;
    for (auto word : {"fnc", "main", "(", ")", ":", "int"})
        if (!matches(scan.next(), word)) return false;
    auto token = scan.next();
    if (matches(token, "using")) {
        for (auto word : {"io", ",", "suspend"})
            if (!matches(scan.next(), word)) return false;
        token = scan.next();
    }
    if (!matches(token, "{")) return false;
    token = scan.next();
    if (matches(token, "sleep_blocking")) return true;
    if (matches(token, "while") || matches(token, "if")) return true;
    if (matches(token, "rt")) return matches(scan.next(), "cooperate");
    if (matches(token, "await")) {
        const auto target = scan.next();
        return matches(target, "sleep") || matches(target, "std") || matches(target, "readable");
    }
    const bool immutable = matches(token, "val");
    if (!immutable && !matches(token, "let")) return false;
    const auto type = scan.next();
    if (matches(type, "int")) return true;
    if (immutable && matches(type, "TaskFuture")) {
        for (auto word : {"<", "int", ">"})
            if (!matches(scan.next(), word)) return false;
        if (scan.next().kind != Kind::Identifier) return false;
        for (auto word : {"=", "task", "<", "int", ">", "{"})
            if (!matches(scan.next(), word)) return false;
        const auto body = scan.next();
        // Keep legacy return-only producers on their existing ABI. Bodies
        // containing continuation steps previously had no executable path.
        return matches(body, "await") || matches(body, "sleep_blocking") ||
            matches(body, "rt") || matches(body, "let") || matches(body, "val") ||
            matches(body, "while") || matches(body, "if");
    }
    if (immutable && type.kind == Kind::Identifier && !matches(type, "Channel"))
        return matches(scan.next(), "=") && matches(scan.next(), "SharedMutex");
    if (!immutable || !matches(type, "Channel")) return false;
    for (auto word : {"<", "int", ">"})
        if (!matches(scan.next(), word)) return false;
    return true;
}

// Narrow current-main forward port of the alias-only Ensemble admission
// case from #575. Do not reserve ordinary user methods named try_publish.
bool singleton_declaration_ahead(std::string_view source,
                                 bool experimental_pointer_int_aot) {
    if (source.find("singleton") == std::string_view::npos) return false;
    try {
        Lexer scan(source, 0, experimental_pointer_int_aot);
        bool declaration = false;
        for (auto token = scan.next(); token.kind != Kind::End; token = scan.next()) {
            if (declaration && token.kind == Kind::Identifier && token.text == "singleton")
                return true;
            declaration = token.kind == Kind::Identifier &&
                (token.text == "define" || (declaration && token.text == "pub"));
        }
    } catch (const std::runtime_error&) {
        // The ordinary scans below report the same lexical error.
    }
    return false;
}

void reject_unlowered_ensemble_publication(std::string_view source,
                                           bool experimental_pointer_int_aot) {
    Lexer scan(source, 0, experimental_pointer_int_aot);
    Token window[5] = {};
    std::size_t count = 0;
    for (auto token = scan.next(); token.kind != Kind::End; token = scan.next()) {
        if (count < 5) {
            window[count++] = token;
        } else {
            for (std::size_t i = 0; i < 4; ++i) window[i] = window[i + 1];
            window[4] = token;
        }
        if (count == 5 &&
            window[0].kind == Kind::Symbol && window[0].text == "." &&
            window[1].kind == Kind::Identifier && window[1].text == "try_publish" &&
            window[2].kind == Kind::Symbol && window[2].text == "(" &&
            window[3].kind == Kind::Identifier && window[3].text == "share" &&
            window[4].kind == Kind::Symbol && window[4].text == "!") {
            throw std::runtime_error(
                "E_ACTOR_PUBSUB_UNSUPPORTED: typed Ensemble Topic.try_publish(share! ...) "
                "requires verified guest lowering at byte " + std::to_string(window[1].offset));
        }
    }
}

} // namespace

NamedRecursiveScalarPlan parse_named_recursive_scalar(std::string_view source) {
    if(source.size()>16384 || source.find("// ores:")!=std::string_view::npos)
        throw std::runtime_error("E_NAMED_STAGE_PROFILE: source budget or target directive");
    require_valid_source_utf8(source);
    return Parser(source,false,false).named_recursive_scalar();
}

Program parse_verified_namespace_source_unresolved(
        std::string_view authenticated_source) {
    // Precondition: independently pinned physical source snapshot. Preserve
    // unresolved imports for the verified namespace graph to authorize.
    // Never run resolve_and_validate_program or emit IR here.
    reject_unlowered_ensemble_publication(authenticated_source, false);
    return Parser(authenticated_source, false, false, true).parse();
}

Program parse_unresolved_program(std::string_view source, bool experimental_owned_int,
                      bool experimental_rt_scalar_loop, bool experimental_pointer_int_aot,
                      int language_version, bool relative_import_unit,
                      bool legacy_source) {
    if (!relative_import_unit && !experimental_pointer_int_aot &&
            !experimental_owned_int && !experimental_rt_scalar_loop &&
            native_continuation_ahead(source)) {
        return Parser(source, false, false, false, 0, false, language_version,
                      false, true).parse_native_continuation();
    }
    // The parser owns the singleton diagnostic, which precedes any body check.
    if (!singleton_declaration_ahead(source, experimental_pointer_int_aot)) {
        reject_unlowered_mutex_constructor(source, experimental_pointer_int_aot);
        reject_unlowered_ensemble_publication(source, experimental_pointer_int_aot);
    }
    Program program = Parser(source, experimental_owned_int,
                             experimental_rt_scalar_loop, false, 0,
                             experimental_pointer_int_aot, language_version,
                             relative_import_unit, false, legacy_source).parse();
    if (experimental_rt_scalar_loop &&
            (program.functions.size() != 1 || !program.functions.front().scalar_while ||
             !program.classes.empty() || !program.actors.empty() ||
             !program.module.empty()))
        throw std::runtime_error("experimental scalar loop requires exactly one standalone function");
    return program;
}

void resolve_and_validate_program(Program& program) {
    // parse_native_continuation verifies scalar ownership, endpoint identity,
    // single observation and matched sends/receives before admitting the plan.
    if (program.native_continuation) return;
    if (program.pointer_int_plan) {
        if (!program.functions.empty() || !program.actors.empty() ||
                !program.classes.empty() || !program.imports.empty() ||
                !program.module.empty() || !program.namespace_name.empty())
            throw std::runtime_error("Pointer<int> source profile forbids mixed runtime declarations");
        // Same existing native ownership checker entrypoint, now publishing
        // an explicit pointer admission bit into the typed HIR.
        validate_i64_ownership(program);
        return;
    }
    // Export directives bind after full-file parsing; package-scoped names
    // remain non-public until the package-aware native linker enforces them.
    std::unordered_map<std::string, std::size_t> export_indices;
    std::vector<FileExport> resolved_exports;
    for (const auto& entry : program.exports) {
        bool class_target = false, function_target = false;
        for (const auto& cls : program.classes)
            if (cls.name == entry.name) class_target = true;
        for (const auto& fn : program.functions)
            if (fn.name == entry.name && fn.method_owner.empty()) function_target = true;
        if (!class_target && !function_target)
            throw std::runtime_error("EXPORT_UNBOUND: " + entry.name);
        if (class_target && function_target)
            throw std::runtime_error("EXPORT_AMBIGUOUS: " + entry.name);
        if ((entry.kind == FileExport::Kind::Class && !class_target) ||
            (entry.kind == FileExport::Kind::Fnc && !function_target))
            throw std::runtime_error("EXPORT_KIND_MISMATCH: " + entry.name);
        const auto [it, inserted] = export_indices.emplace(entry.name, resolved_exports.size());
        if (!inserted) {
            if (resolved_exports[it->second].visibility != entry.visibility)
                throw std::runtime_error("EXPORT_VISIBILITY_CONFLICT: " + entry.name);
            continue; // Both directives independently resolve to the same local binding.
        }
        auto resolved = entry;
        resolved.kind = class_target ? FileExport::Kind::Class : FileExport::Kind::Fnc;
        resolved_exports.push_back(std::move(resolved));
        if (class_target) {
            for (auto& cls : program.classes) if (cls.name == entry.name) {
                if (entry.visibility == FileExport::Visibility::Package && cls.exported)
                    throw std::runtime_error("EXPORT_VISIBILITY_CONFLICT: " + entry.name);
                if (entry.visibility == FileExport::Visibility::Public) cls.exported = true;
            }
        } else {
            for (auto& fn : program.functions) if (fn.name == entry.name && fn.method_owner.empty()) {
                if (entry.visibility == FileExport::Visibility::Package && fn.exported)
                    throw std::runtime_error("EXPORT_VISIBILITY_CONFLICT: " + entry.name);
                if (entry.visibility == FileExport::Visibility::Public) fn.exported = true;
            }
        }
    }
    program.exports = std::move(resolved_exports);
    // Narrow standalone two-i64 inverted source only. The independent
    // verified-MIR pass rejects all other source metadata and effects before
    // any lowering. The normal function pipeline remains unchanged.
    if (!program.inverted_structs.empty() || program.inverted_main) {
        if (program.inverted_structs.size() != 1 || !program.inverted_main)
            throw std::runtime_error("DOP_INVERTED_BACKEND_UNSUPPORTED: no admitted bounded local main");
        (void)dop::mir::verify_production_inverted_i64(program);
        return;
    }
    // A host-only, parsed namespace AST is not a codegen authorization.
    // Prevent callers of the general validator from taking a parsed v2
    // namespace source around the default frontend's executable gate.
    // The single admitted exception is the namespace checked-scalar main
    // slice, re-proved here from the AST rather than trusted from a flag.
    if (!program.namespace_imports.empty() ||
            (!program.namespace_name.empty() &&
                (!program.functions.empty() || !program.classes.empty() ||
                 !program.actors.empty() || !program.contracts.empty() ||
                 !program.cooperative_loops.empty() || !program.generators.empty()) &&
                !namespace_checked_scalar_main(program)))
        throw std::runtime_error(
            "NAMESPACE_RUNTIME_BACKEND_UNSUPPORTED: verified namespace AST requires typed cross-unit lowering");
    if (!program.imports.empty())
        throw std::runtime_error("native imports require filesystem module resolution");
    resolve_native_methods(program);
    resolve_native_sums(program);
    resolve_future_pipeline_contracts(program);
    // A closed, synchronous projection cannot store, return or consume a
    // class reference. Give plain class parameters the existing shared ABI
    // only for this shape. Other signatures still need explicit authority.
    for (auto& fn : program.functions) {
        if (!fn.result || fn.returns_void || !fn.return_class.empty() || !fn.return_sum.empty() ||
                fn.return_type != ScalarType::I64 || (fn.exported && fn.method_owner.empty()) || fn.foreign_import ||
                fn.async_source_i64 || fn.scalar_while || fn.bounded_actor_churn ||
                !fn.locals.empty() || !fn.statements.empty() || !fn.early_returns.empty() ||
                !fn.actor_actions.empty() || !fn.actor_field_writes.empty() || !fn.actor_spawns.empty() ||
                !fn.actor_task_await_name.empty() || !fn.ready_await_actor.empty() || !fn.done_await_actor.empty() ||
                !fn.source_tasks.empty() || !fn.future_pipelines.empty() || fn.caught_throw_value ||
                !fn.caught_throw_defers.empty() || !fn.generic_parameters.empty() ||
                !fn.c_export_u32_symbol.empty() || fn.has_declared_effects || (fn.native_internal && fn.method_owner.empty())) continue;
        using K = Expression::Kind;
        const auto field_read = [&](const Expression& e) {
            if (e.kind != K::Field || !e.left || e.left->kind != K::Variable) return false;
            return std::any_of(fn.parameters.begin(), fn.parameters.end(), [&](const Parameter& p) {
                return p.name == e.left->name && !p.class_name.empty() && p.name != "self";
            });
        };
        const auto& e = *fn.result;
        if (!field_read(e) && !((e.kind == K::Add || e.kind == K::Subtract) &&
                e.left && e.right && field_read(*e.left) && field_read(*e.right))) continue;
        for (auto& p : fn.parameters) {
            if (p.mode != Parameter::Mode::Value || p.class_name.empty() || p.name == "self") continue;
            p.mode = Parameter::Mode::Borrow;
            p.implicit_class_reader = true;
        }
    }
    Parser::validate_complete(program);
    validate_i64_ownership(program);
    try {
        validate_native_scalar_types(program);
    } catch (...) {
        // Preserve the established diagnostic/check ordering for the native
        // compiler while ensuring a later scalar-type failure revokes every
        // lowering authorization published by the ownership pass.
        for (auto& function : program.functions)
            for (auto& pipeline : function.future_pipelines)
                pipeline.ownership_admitted = false;
        throw;
    }
}

// Host-only declaration projection, no Program or executable authorization.
std::vector<std::string> inspect_par_unary_graph_rows(std::string_view source) {
    return Parser(source, false, false).par_protocol_declaration_preflight(true);
}

Program parse_program(std::string_view source, bool experimental_owned_int,
                      bool experimental_rt_scalar_loop, bool experimental_pointer_int_aot,
                      int language_version) {
    auto program = parse_unresolved_program(source, experimental_owned_int,
        experimental_rt_scalar_loop, experimental_pointer_int_aot, language_version);
    resolve_and_validate_program(program);
    return program;
}

// Select only an explicit, complete type-first formal in a struct-led
// module. Never interpret a comment, string, parameter name or type named
// byval as the modifier. This probe grants no permission to emit IR.
bool has_direct_pair_formal(std::string_view source) {
    if (source.find("byval")==source.npos) return false;
    Lexer scan(source);
    const auto word=[](Token t, std::string_view value) {
        return t.kind==Kind::Identifier && t.text==value;
    };
    if (!word(scan.next(),"define") || !word(scan.next(),"struct")) return false;
    bool parameters=false;
    Token previous{};
    for (;;) {
        const auto token=scan.next();
        if (token.kind==Kind::End) return false;
        if (word(token,"fnc")) parameters=true;
        if (token.kind==Kind::Symbol && (token.text==")" || token.text=="{")) parameters=false;
        if (parameters && word(token,"byval") &&
            ((previous.kind==Kind::Symbol && (previous.text=="(" || previous.text==",")) ||
             word(previous,"rebind"))) {
            auto look=scan;
            auto type=look.next();
            auto name=look.next();
            if (word(type,"borrow") && name.kind==Kind::Symbol && name.text=="!") {
                type=look.next();
                name=look.next();
            }
            const auto end=look.next();
            if (type.kind==Kind::Identifier && name.kind==Kind::Identifier &&
                end.kind==Kind::Symbol && (end.text=="," || end.text==")")) return true;
        }
        previous=token;
    }
}

std::string emit_direct_pair_module(std::string_view source) {
    if (source.size()>16384 || source.find(char(0))!=source.npos ||
        source.find("// ores:")!=source.npos)
        throw std::runtime_error("E_BYVAL_INPUT: invalid module");
    return Parser(source,false,false).direct_pair_module();
}

Program parse_verified_strict_i64(std::string_view source, int language_version) {
    reject_unlowered_mutex_constructor(source, false);
    auto program = Parser(source, false, false, false, 0, false, language_version).parse_strict_i64();
    resolve_and_validate_program(program);
    return program;
}

Program parse_verified_protocol_actor_library(std::string_view source, int language_version) {
    auto program = Parser(source, false, false, false, 0, false, language_version).parse(true);
    if (program.protocol_actors.empty())
        throw std::runtime_error("E_PROTOCOL_ACTOR: host protocol artifact requires a verified protocol actor");
    resolve_and_validate_program(program);
    return program;
}

} // namespace oreslang
