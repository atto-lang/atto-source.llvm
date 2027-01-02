#pragma once

#include <string>
#include <string_view>

namespace oreslang::borrow_report {

// atto-borrow-backend-report-v1 records for one source file, one JSON line
// per top-level function plus <module> lines for rejections that cannot be
// attributed to a function. Each record carries the LLVM checker's own
// verdict ("local") and, for functions inside the llvm-structured-v1
// profile, the canonical atto-borrow-mir-v1 lowering that the master
// checker (atto-lang/atto-borrow-checker.rs) re-verifies. Functions outside
// the profile carry "mirUnavailable" with a reason: never a partial MIR.
inline constexpr std::string_view kSchema = "atto-borrow-backend-report-v1";
inline constexpr std::string_view kProfile = "llvm-structured-v1";

std::string report(std::string_view source, std::string_view source_path,
                   std::string_view compiler_git_sha);

// Backend diagnostic code for a checker message: an explicit "E_*:" prefix,
// else an ownership family code chosen from the message text.
std::string code_of(std::string_view message);

} // namespace oreslang::borrow_report
