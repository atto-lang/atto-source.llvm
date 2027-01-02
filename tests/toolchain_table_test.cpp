// The [toolchain] table (atto-spec toolchain-requirements-v1) in both C++ manifest readers.
#include "oreslang/frontend/PathPackageGraph.hpp"
#include "oreslang/imports/ManifestSourceResolver.hpp"
#include <chrono>
#include <iostream>

namespace fs = std::filesystem;

static void require(bool condition, const std::string& why) {
    if (!condition) throw std::runtime_error(why);
}
/// The message of the error, or "accepted".
template<typename Run> static std::string outcome(Run&& run) {
    try { run(); } catch (const std::exception& error) { return error.what(); }
    return "accepted";
}

int main(int count, char** arguments) try {
    require(count == 2, "usage: toolchain_table_test CASES");
    std::ifstream input(arguments[1]);
    const std::string cases((std::istreambuf_iterator<char>(input)), {});
    const auto section = [&](const std::string& from, const std::string& to) {
        const auto start = cases.find('"' + from + '"'), end = cases.find('"' + to + '"');
        require(start != cases.npos && end != cases.npos && start < end, "missing section " + from);
        return cases.substr(start + from.size() + 2, end - start - from.size() - 2);
    };
    // The cases have no escapes, so every string ends at the next quote.
    const auto strings = [](const std::string& text, const std::string& before) {
        std::vector<std::string> found;
        for (std::size_t at = 0; (at = text.find(before + '"', at)) != text.npos;) {
            at += before.size() + 1;
            const auto end = text.find('"', at);
            found.push_back(text.substr(at, end - at));
            at = end + 1;
        }
        return found;
    };
    const auto valid = strings(section("requirements", "invalidRequirements"), "\"text\": ");
    const auto invalid = strings(section("invalidRequirements", "invalidTables"), "");
    require(valid.size() == 24 && invalid.size() == 33, "another number of cases");

    const auto folder = fs::canonical(fs::temp_directory_path()) /
        ("atto-toolchain-table-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(folder / "app");
    fs::create_directories(folder / "dependency");
    const auto write = [](const fs::path& path, const std::string& text) { std::ofstream(path) << text; };
    write(folder / "app/main.atto", "pub fnc main(): int { return 1; }");
    const std::string dependency = "[package]\nname = \"@acme.demo.dependency\"\nversion = \"1.0.0\"\n";
    // The package that is built, a dependency of it, a package with a plain name, and the other reader.
    const auto outcomes = [&](const std::string& table) {
        std::vector<std::string> all;
        const auto graph = [&] { (void)oreslang::frontend::PathPackageGraph::discover(folder / "app/main.atto"); };
        const std::string app = "[package]\nname = \"@acme.demo.app\"\nversion = \"1.0.0\"\n"
            "[dependencies]\n\"@acme.demo.dependency\" = { path = \"../dependency\" }\n";
        write(folder / "app/.atto.pkg.toml", app + table);
        write(folder / "dependency/.atto.pkg.toml", dependency);
        all.push_back(outcome(graph));
        write(folder / "app/.atto.pkg.toml", app);
        write(folder / "dependency/.atto.pkg.toml", dependency + table);
        all.push_back(outcome(graph));
        write(folder / "app/.atto.pkg.toml", "[package]\nname = \"plain\"\nversion = \"1.0.0\"\n" + table);
        all.push_back(outcome(graph));
        write(folder / "app/.atto.pkg.toml", "schema_version = \"1\"\n" + table);
        all.push_back(outcome(graph));
        all.push_back(outcome([&] { (void)oreslang::imports::read_project(folder / "app/main.atto"); }));
        return all;
    };
    const auto expect = [&](const std::string& table, const std::string& part) {
        for (const auto& result : outcomes(table))
            require(result.find(part) != result.npos, table + "gave: " + result);
    };
    for (const auto& text : valid) expect("[toolchain]\nattoc = \"" + text + "\"\natto = \"" + text + "\" # why\n", "accepted");
    expect("[toolchain]\n", "accepted");
    for (const auto& text : invalid) expect("[toolchain]\natto = \"" + text + "\"\n", "[toolchain].atto needs a version requirement");
    expect("[toolchain]\nnode = \"24\"\n", "node");
    expect("[toolchain]\nAttoc = \"^0.2\"\n", "Attoc");
    expect("[toolchain]\nattoc = 2\n", "string");
    expect("[toolchain]\nattoc = [\"^0.2\"]\n", "string");
    expect("[toolchain]\nattoc = \"^0.2\"\nattoc = \"^0.2\"\n", "duplicate");
    expect("[toolchain]\n[toolchain]\n", "duplicate");

    // zed's own manifest has no such table in this reader.
    write(folder / "app/.atto.pkg.toml", "schema_version = \"1\"\n");
    write(folder / "app/.zpkg.toml", "[toolchain]\nattoc = \"^0.2\"\n");
    require(outcome([&] { (void)oreslang::imports::read_project(folder / "app/main.atto"); }) ==
        "unsupported TOML table: toolchain", ".zpkg.toml");
    std::string longest = "1";
    for (int i = 1; i < 32; ++i) longest += ",1";
    require(oreslang::toolchain_table::requirement(longest) && !oreslang::toolchain_table::requirement(longest + ",1"), "32 parts");
    fs::remove_all(folder);
    std::cout << "TOOLCHAIN_TABLE_PASS valid=" << valid.size() << " invalid=" << invalid.size() << '\n';
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
