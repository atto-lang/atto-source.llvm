#pragma once
// The [toolchain] table of a manifest (atto-spec toolchain-requirements-v1).
// Only its form is checked. The versions are not compared: `attoc` names
// another compiler than this one.
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace oreslang::toolchain_table {
inline constexpr std::string_view RequirementHelp =
    "needs a version requirement, such as \"^0.2\", \">=0.2, <0.4\", \"1.26\" or \"0.2.5\"";

inline bool known_key(std::string_view key) { return key == "attoc" || key == "atto"; }

namespace detail {
inline std::vector<std::string_view> split(std::string_view text, char separator) {
    std::vector<std::string_view> parts;
    for (;;) {
        const auto end = text.find(separator);
        parts.push_back(text.substr(0, end));
        if (end == text.npos) return parts;
        text.remove_prefix(end + 1);
    }
}
inline std::string_view trim(std::string_view text, std::string_view blanks) {
    const auto start = text.find_first_not_of(blanks);
    if (start == text.npos) return {};
    return text.substr(start, text.find_last_not_of(blanks) - start + 1);
}
inline bool digits(std::string_view text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}
inline bool extra_zero(std::string_view text) { return text.size() > 1 && text.front() == '0' && digits(text); }
inline bool number(std::string_view text) {
    std::uint64_t value = 0;
    return digits(text) && !extra_zero(text) &&
        std::from_chars(text.data(), text.data() + text.size(), value).ec == std::errc{};
}
inline bool wildcard(std::string_view text) { return text == "*" || text == "x" || text == "X"; }
inline bool words(std::string_view text, bool extra_zeros) {
    const auto parts = split(text, '.');
    return std::all_of(parts.begin(), parts.end(), [&](std::string_view part) {
        return !part.empty() && (extra_zeros || !extra_zero(part)) && std::all_of(part.begin(), part.end(), [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
        });
    });
}
// One to three numbers, of which the last ones may be `*`. Only three numbers
// can have a prerelease and build metadata.
inline bool version(std::string_view text) {
    const auto plus = text.find('+');
    const auto build = plus == text.npos ? std::string_view{} : text.substr(plus + 1);
    text = text.substr(0, plus);
    const auto minus = text.find('-');
    const auto prerelease = minus == text.npos ? std::string_view{} : text.substr(minus + 1);
    const auto parts = split(text.substr(0, minus), '.');
    const auto open = std::find_if_not(parts.begin(), parts.end(), number);
    return parts.size() <= 3 && open != parts.begin() && std::all_of(open, parts.end(), wildcard) &&
        ((plus == text.npos && minus == text.npos) || open - parts.begin() == 3) &&
        (minus == text.npos || words(prerelease, false)) && (plus == text.npos || words(build, true));
}
} // namespace detail

inline bool requirement(std::string_view text) {
    text = detail::trim(text, " \t\r\n\f\v");
    if (detail::wildcard(text) || text == "latest") return true;
    const auto parts = detail::split(text, ',');
    return parts.size() <= 32 && std::all_of(parts.begin(), parts.end(), [](std::string_view part) {
        part = detail::trim(part, " ");
        for (const std::string_view sign : {">=", "<=", ">", "<", "=", "~", "^"})
            if (part.substr(0, sign.size()) == sign) {
                part.remove_prefix(sign.size());
                break;
            }
        return detail::version(detail::trim(part, " "));
    });
}
} // namespace oreslang::toolchain_table
