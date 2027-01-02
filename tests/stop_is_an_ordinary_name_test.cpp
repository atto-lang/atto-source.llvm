// `stop!` is the reserved operation; bare `stop` is an ordinary name (atto-spec #1223).
#include "oreslang/frontend/Parser.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

static void require(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

static std::string rejection(const std::string& source) {
    try { (void)oreslang::parse_program(source); }
    catch (const std::exception& error) { return error.what(); }
    return {};
}

int main() try {
    const auto names = oreslang::parse_program(
        "fnc stop(int stop): int { return stop + 1; } "
        "pub fnc main(): int { let int stop = 1; set stop <- stop + 1; return stop(stop); }");
    require(names.functions.size() == 2, "stop must name a function, a parameter and a local");

    const std::string worker =
        "define serial actor Worker as { state { let total: int = 0; } "
        "pub fnc on_message(int n): int { "
        "self.handle_state(critical-write |s| -> { s.total = s.total + n; }); "
        "return self.handle_state(critical-read |s| -> s.total); } } "
        "pub fnc main(): int { const worker = spawn Worker(); worker.send(1); ";
    for (const std::string stop : {"stop! worker;", "stop! /* gap */ worker;", "worker.stop();"}) {
        const auto program = oreslang::parse_program(worker + stop + " return 0; }");
        require(program.functions.back().actor_stops == std::vector<std::string>{"worker"},
                "actor stop was not recorded: " + stop);
    }
    require(rejection(worker + "stop!worker; return 0; }").find("E_BANG_KEYWORD_WHITESPACE") !=
                std::string::npos, "stop! needs whitespace");
    require(rejection(worker + "stop worker; return 0; }").find("E_STOP_REQUIRES_BANG") !=
                std::string::npos, "the bare spelling needs a precise error");
    require(!rejection(worker + "return 0; }").empty(), "an actor that is never stopped");

    // A class value's own stop method is a call, never an actor stop.
    for (const std::string body : {"timer.stop(); return 0;", "return timer.stop();"}) {
        const auto timer = oreslang::parse_program(
            "define class Timer as pub final int ticks: 1; pub stop(): int { return self.ticks; } end "
            "pub fnc main(): int { val timer = new Timer(); " + body + " }");
        for (const auto& function : timer.functions)
            require(function.actor_stops.empty(), "a class method became an actor stop: " + body);
    }
    std::cout << "PASS stop is an ordinary name\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
