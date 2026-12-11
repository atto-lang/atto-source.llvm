#include "oreslang/frontend/Parser.hpp"
#include <iostream>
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
    const std::string good = R"ATTO(define protocol FileSession
    sends OpenFile, ReadFile, CloseFile
    receives OpenResult, ReadResult, CloseResult
as
    initial Unopened
    define state Unopened as
        on OpenFile -> Opened replies OpenResult
    end
    define state Opened as
        on ReadFile -> Opened replies ReadResult
        on CloseFile -> Closed replies CloseResult
    end
    define state Closed as
        terminal
    end
end
)ATTO";
    expect(good, "E_PROTOCOL_RUNTIME_UNSUPPORTED");
    auto legacy = change(good, "    sends OpenFile, ReadFile, CloseFile\n    receives OpenResult, ReadResult, CloseResult\n", "");
    legacy = change(legacy, "define state Unopened", "state Unopened");
    legacy = change(legacy, "define state Opened", "state Opened");
    legacy = change(legacy, "define state Closed as\n        terminal\n    end", "terminal state Closed");
    expect(legacy, "E_PROTOCOL_RUNTIME_UNSUPPORTED");
    expect(change(good, "sends OpenFile, ReadFile, CloseFile", "sends OpenFile, CloseFile"), "E_PROTOCOL_HEADER_MISMATCH");
    expect(change(good, "sends OpenFile, ReadFile", "sends OpenFile, OpenFile, ReadFile"), "E_PROTOCOL_DUPLICATE");
    expect(change(good, "on OpenFile -> Opened", "on OpenFile -> Foreign"), "E_PROTOCOL_STATE");
    expect(change(good, "        terminal\n", "        terminal\n        on ReadFile -> Opened replies ReadResult\n"), "E_PROTOCOL_STATE");
    expect(change(good, "on ReadFile -> Opened", "on ReadFile -> Unopened"), "E_PROTOCOL_RUNTIME_UNSUPPORTED");
    expect(change(good, "on OpenFile -> Opened replies OpenResult", "on OpenFile -> Opened"), "E_PROTOCOL_REPLY_REQUIRED");
    expect(change(good, "sends OpenFile, ReadFile", "sends OpenFile,, ReadFile"), "E_PROTOCOL_SYNTAX");
    expect(change(good, "initial Unopened", "initial \"Unopened\""), "E_PROTOCOL_SYNTAX");
    (void)oreslang::parse_program("pub fnc main(): int { return 42; }");
    std::cout << "PASS native declaration-only protocol preflight (10 protocol cases + scalar control); NOT guest protocol execution\n";
}
