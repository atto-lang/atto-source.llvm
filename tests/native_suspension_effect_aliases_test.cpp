#include "oreslang/frontend/Parser.hpp"
#include <stdexcept>
#include <string>
#include <string_view>
#include <iostream>

static void rejects(const std::string& source, std::string_view diagnostic) {
    try {
        (void)oreslang::parse_program(source);
    } catch (const std::exception& e) {
        if (std::string_view(e.what()).find(diagnostic) != std::string_view::npos)
            return;
        throw std::runtime_error(std::string("unexpected compiler diagnostic: ") + e.what());
    }
    throw std::runtime_error("unsupported suspension unexpectedly admitted");
}

int main() {
    for (std::string_view spelling : {"suspends", "susp", "async", "\xE2\xA7\x96", "\xE2\x88\x82"}) {
        const std::string effect(spelling);
        rejects(effect + " fnc helper(): int { return 42; }",
                "native suspends declaration requires suspension-aware");
        const auto actor = std::string("define actor Worker as { state { let total: int = 0; } pub ") +
            effect + " mtd on_message(int n): int { let Task<int> child = task { return 21 * 2; }; return await child; } } "
            "pub fnc main(): int { return 0; }";
        // Each effect spelling preserves the same resolved actor await edge.
        const auto staged = oreslang::parse_program(actor);
        if (staged.actors.size() != 1 ||
                staged.actors[0].on_message.actor_task_await_name != "child")
            throw std::runtime_error("suspension alias lost staged actor await marker");
        (void)oreslang::parse_program("pub fnc main(): int { return 42; } // " + effect);
    }
    for (std::string_view both : {"async susp", "susp async", "async async", "susp suspends"}) {
        const std::string pair(both);
        rejects(pair + " fnc helper(): int { return 42; }", "E_CALLABLE_MODIFIERS");
        rejects("pub " + pair + " fnc main(): int { return 42; }", "E_CALLABLE_MODIFIERS");
    }
    for (std::string_view mixed : {"async critical", "critical async"})
        rejects("pub " + std::string(mixed) + " fnc main(): int { return 42; }",
                "E_CRITICAL_SUSPENDS_DECL");
    // In front of a generator `async` makes an async iterator, so it is not the alias.
    rejects("pub async fnc gen* values(): AsyncIterator<int> { yield 1; return; }",
            "native generator v1 requires");
    rejects("async fnc gen(): int { return 42; }",
            "native suspends declaration requires suspension-aware");
    // A call gives the value. Only a fnc that returns Future<int> gives a Future.
    rejects("async fnc source(): int { return 20; } fnc next(int n): int { return n + 1; } "
            "pub fnc main(): int { let Future<int> f = rt take source() |> next(); "
            "let int n = await f; return n; }",
            "native suspends declaration requires suspension-aware");
    (void)oreslang::parse_program(
        "fnc source(): Future<int> { ^ task<int> { ^ 20; }; } fnc next(int n): int { return n + 1; } "
        "pub fnc main(): int { let Future<int> f = rt take source() |> next(); "
        "let int n = await f; return n; }");
    rejects("fnc source(): Future<int> { return 20; } pub fnc main(): int { return 0; }",
            "must be one `return task { return value; };`");
    (void)oreslang::parse_program("pub fnc main(): int { val int suspension = 42; return suspension; }");
    std::cout << "NATIVE_SUSPENSION_ALIAS_ADMISSION_PASS\n";
}
