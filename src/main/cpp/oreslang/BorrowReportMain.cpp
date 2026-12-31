// atto-llvm-borrow-report: emit atto-borrow-backend-report-v1 JSONL for the
// master borrow checker (atto-lang/atto-borrow-checker.rs cross-check).
//
//   atto-llvm-borrow-report --emit-borrow-report <source.atto>... --out <report.jsonl>
//                           [--compiler-git-sha SHA]
//
// Host-only: parses and ownership-checks each file; emits no LLVM IR.
#include "oreslang/types/BorrowReportV1.hpp"

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    std::vector<std::string> sources;
    std::string out_path;
    std::string sha(40, '0');
    bool emit = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--emit-borrow-report") emit = true;
        else if (arg == "--out" && i + 1 < argc) out_path = argv[++i];
        else if (arg == "--compiler-git-sha" && i + 1 < argc) sha = argv[++i];
        else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "unknown option " << arg << "\n";
            return 2;
        } else sources.push_back(arg);
    }
    if (!emit || out_path.empty() || sources.empty()) {
        std::cerr << "usage: atto-llvm-borrow-report --emit-borrow-report <source.atto>... "
                     "--out <report.jsonl> [--compiler-git-sha SHA]\n";
        return 2;
    }
    std::ofstream out(out_path, std::ios::binary);
    if (!out) {
        std::cerr << "cannot write " << out_path << "\n";
        return 2;
    }
    constexpr std::size_t kMaxSource = 1 << 20;
    for (const auto& path : sources) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            std::cerr << "cannot read " << path << "\n";
            return 2;
        }
        std::ostringstream text;
        text << in.rdbuf();
        const std::string source = text.str();
        if (source.size() > kMaxSource) {
            std::cerr << "source too large: " << path << "\n";
            return 2;
        }
        out << oreslang::borrow_report::report(source, path, sha);
    }
    return out ? 0 : 1;
}
