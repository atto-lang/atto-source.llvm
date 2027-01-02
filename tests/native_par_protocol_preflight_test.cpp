#include "oreslang/frontend/Parser.hpp"
#include <iostream>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
void expect(std::string_view source, std::string_view diagnostic) {
    try { (void)oreslang::parse_program(source); }
    catch (const std::exception& ex) {
        if (std::string_view(ex.what()).find(diagnostic) != std::string_view::npos) return;
        throw std::runtime_error(std::string("unexpected diagnostic: ") + ex.what());
    }
    throw std::runtime_error("protocol preflight must never produce a guest Program");
}
std::string change(std::string source, std::string_view before, std::string_view after) {
    const auto pos = source.find(before);
    if (pos == std::string::npos || source.find(before, pos + before.size()) != std::string::npos)
        throw std::runtime_error("fixture mutation not unique");
    source.replace(pos, before.size(), after);
    return source;
}
}
int main() {
    const auto fixture = [](const char* name) {
        const auto path = std::string(ATTO_PAR_FIXTURE_ROOT) + "/" + name + ".atto";
        std::ifstream in(path, std::ios::binary);
        if (!in) throw std::runtime_error("missing canonical fixture: " + path);
        std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (in.bad() || source.empty()) throw std::runtime_error("unreadable canonical fixture: " + path);
        return source;
    };
    std::ifstream vectors(std::string(ATTO_PAR_FIXTURE_ROOT) + "/file-session-unary-graph-v1.tsv", std::ios::binary);
    if (!vectors) throw std::runtime_error("missing shared graph vector");
    const std::string expected((std::istreambuf_iterator<char>(vectors)), std::istreambuf_iterator<char>());
    const auto graph = oreslang::inspect_par_unary_graph_rows(fixture("file-session-static-valid"));
    std::string actual;
    for (const auto& row : graph) actual += row + "\n";
    if (graph.size() != 12 || actual != expected)
        throw std::runtime_error("native compiler declaration graph differs from shared vector");
    if (graph != oreslang::inspect_par_unary_graph_rows(fixture("file-session-legacy-equivalent")))
        throw std::runtime_error("legacy declaration graph mismatch");
    try {
        (void)oreslang::inspect_par_unary_graph_rows(change(fixture("file-session-static-valid"),
            "replies OpenResult", "streams OpenResult"));
        throw std::runtime_error("stream incorrectly admitted to unary graph");
    } catch (const std::exception& e) {
        if (std::string_view(e.what()).find("E_PROTOCOL_REPLY_MISMATCH") == std::string_view::npos) throw;
    }
    expect(fixture("file-session-static-valid"), "E_PROTOCOL_RUNTIME_UNSUPPORTED");
    expect(fixture("file-session-legacy-equivalent"), "E_PROTOCOL_RUNTIME_UNSUPPORTED");
    expect(fixture("file-session-header-mismatch"), "E_PROTOCOL_HEADER_MISMATCH");
    expect(fixture("file-session-terminal-outgoing"), "E_PROTOCOL_STATE");
    expect(fixture("file-session-foreign-target"), "E_PROTOCOL_STATE");
    const auto client = fixture("file-session-static-valid");
    expect(change(client, "return 0;", "spawn FileServer(); return 0;"), "E_PROTOCOL_CFG_UNSUPPORTED");
    expect(change(client, "opened_result: OpenResult", "opened_result: ReadResult"), "E_PROTOCOL_REPLY_MISMATCH");
    expect(change(client, "await opening?", "await opening"), "E_PROTOCOL_REPLY_REQUIRED");
    expect(change(client, "closed.complete_protocol();", ""), "E_PROTOCOL_TERMINAL_INCOMPLETE");
    expect(change(client, "closed.complete_protocol();", "closed.complete_protocol(); closed.complete_protocol();"), "E_PROTOCOL_AFFINE_HANDLE");
    expect(change(client, "return 0;", "val another = await spawn FileServer(); return 0;"), "E_PROTOCOL_TERMINAL_INCOMPLETE");
    const std::string good = R"ATTO(define protocol FileSession
    sends OpenFile, ReadFile, CloseFile
    receives OpenResult, ReadResult, CloseResult
as
    initial Unopened
    state Unopened as
        on OpenFile -> Opened replies OpenResult
    end
    state Opened as
        on ReadFile -> Opened replies ReadResult
        on CloseFile -> Closed replies CloseResult
    end
    state Closed as
        terminal
    end
end
)ATTO";
    expect(good, "E_PROTOCOL_RUNTIME_UNSUPPORTED");
    auto legacy = change(good, "    sends OpenFile, ReadFile, CloseFile\n    receives OpenResult, ReadResult, CloseResult\n", "");
    legacy = change(legacy, "state Closed as\n        terminal\n    end", "terminal state Closed");
    expect(legacy, "E_PROTOCOL_RUNTIME_UNSUPPORTED");
    expect(change(good, "state Unopened as", "define state Unopened as"), "E_PROTOCOL_SYNTAX");
    expect(change(good, "sends OpenFile, ReadFile, CloseFile", "sends OpenFile, CloseFile"), "E_PROTOCOL_HEADER_MISMATCH");
    expect(change(good, "sends OpenFile, ReadFile", "sends OpenFile, OpenFile, ReadFile"), "E_PROTOCOL_DUPLICATE");
    expect(change(good, "on OpenFile -> Opened", "on OpenFile -> Foreign"), "E_PROTOCOL_STATE");
    expect(change(good, "        terminal\n", "        terminal\n        on ReadFile -> Opened replies ReadResult\n"), "E_PROTOCOL_STATE");
    expect(change(good, "on ReadFile -> Opened", "on ReadFile -> Unopened"), "E_PROTOCOL_RUNTIME_UNSUPPORTED");
    expect(change(good, "on OpenFile -> Opened replies OpenResult", "on OpenFile -> Opened"), "E_PROTOCOL_REPLY_REQUIRED");
    expect(change(good, "sends OpenFile, ReadFile", "sends OpenFile,, ReadFile"), "E_PROTOCOL_SYNTAX");
    expect(change(good, "initial Unopened", "initial \"Unopened\""), "E_PROTOCOL_SYNTAX");
    (void)oreslang::parse_program("pub fnc main(): int { return 42; }");
    std::cout << "PASS native protocol declaration and session preflight; NOT guest protocol execution\n";
}
