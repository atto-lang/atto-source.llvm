#pragma once

#include "oreslang/frontend/ProjectRootImport.hpp"
#include "oreslang/frontend/SourceInput.hpp"
#include "oreslang/ToolchainTable.hpp"
#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <vector>
#include <utility>

namespace oreslang::frontend {
// Declared path-package admission for the native source linker. A bounded,
// closed manifest-table profile is used until the full TOML/lock provider is
// integrated. Unsupported source authorities fail before opening guest files.
class PathPackageGraph {
    using Table = std::map<std::string, std::string>;
    using Tables = std::map<std::string, Table>;
    static constexpr std::size_t MaxManifest = 64u * 1024u;
    struct Package {
        std::filesystem::path directory;
        std::string name;
        Table dependencies, namespaces, exports;
        std::vector<std::filesystem::path> source_roots;
    };
    std::map<std::string, Package> packages_;
    std::string root_name_;
    std::vector<std::string> cycles_;
    /// The package in each folder that was read, so that it is read only once.
    std::map<std::filesystem::path, std::string> names_;

    static std::string trim(std::string value) {
        const auto start = value.find_first_not_of(" \t\r");
        if (start == std::string::npos) return {};
        return value.substr(start, value.find_last_not_of(" \t\r") - start + 1);
    }
    static bool identifier(std::string_view value) {
        const auto ascii_letter = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); };
        if (value.empty() || (!ascii_letter(value.front()) && value.front() != '_')) return false;
        return std::all_of(value.begin(), value.end(), [&](char ch) {
            return ascii_letter(ch) || (ch >= '0' && ch <= '9') || ch == '_';
        });
    }
    static std::vector<std::string> split(std::string_view value, char separator) {
        std::vector<std::string> parts;
        std::size_t start = 0;
        for (;;) {
            const auto end = value.find(separator, start);
            parts.emplace_back(value.substr(start, end == value.npos ? value.size() - start : end - start));
            if (end == value.npos) return parts;
            start = end + 1;
        }
    }
    static bool scoped_name(std::string_view value) {
        if (value.empty() || value.front() != '@') return false;
        const auto parts = split(value.substr(1), '.');
        const auto first = [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'); };
        return parts.size() == 3 && std::all_of(parts.begin(), parts.end(), [&](const std::string& part) {
            return !part.empty() && part.size() <= 64 && first(part.front()) &&
                std::all_of(part.begin(), part.end(), [&](char ch) { return first(ch) || ch == '_' || ch == '-'; });
        });
    }
    static bool version(std::string_view value) {
        const auto parts = split(value, '.');
        return parts.size() == 3 && std::all_of(parts.begin(), parts.end(), [](const std::string& part) {
            return !part.empty() && part.size() <= 9 && (part.size() == 1 || part.front() != '0') &&
                std::all_of(part.begin(), part.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
        });
    }
    static std::string quoted(std::string_view value) {
        if (value.size() < 2 || (value.front() != '\'' && value.front() != '"') || value.back() != value.front())
            throw std::runtime_error("E_PACKAGE_MANIFEST: expected quoted string");
        value.remove_suffix(1);
        char delimiter = value.front();
        value.remove_prefix(1);
        if (value.find(delimiter) != value.npos || value.find('\\') != value.npos)
            throw std::runtime_error("E_PACKAGE_MANIFEST: escaped strings are unsupported");
        return std::string(value);
    }
    static std::string strip_comment(const std::string& line) {
        char quote = 0;
        for (std::size_t i = 0; i < line.size(); ++i) {
            const unsigned char ch = line[i];
            if (ch < 32 && ch != '\r' && ch != '\t')
                throw std::runtime_error("E_PACKAGE_MANIFEST: control character");
            if (!quote) {
                if (ch == '#') return line.substr(0, i);
                if (ch == '\'' || ch == '"') quote = static_cast<char>(ch);
            } else if (ch == quote) quote = 0;
            else if (ch == '\\') throw std::runtime_error("E_PACKAGE_MANIFEST: escaped strings are unsupported");
        }
        if (quote) throw std::runtime_error("E_PACKAGE_MANIFEST: unterminated string");
        return line;
    }
    static std::pair<std::string, std::string> assignment(const std::string& line) {
        const auto equals = line.find('=');
        if (equals == std::string::npos) throw std::runtime_error("E_PACKAGE_MANIFEST: expected assignment");
        std::string key = trim(line.substr(0, equals)), value = trim(line.substr(equals + 1));
        if (!key.empty() && (key.front() == '"' || key.front() == '\'')) key = quoted(key);
        else if (!identifier(key)) throw std::runtime_error("E_PACKAGE_MANIFEST: invalid table key");
        if (value.empty()) throw std::runtime_error("E_PACKAGE_MANIFEST: expected value");
        return {key, value};
    }
    static Tables tables(const std::string& text) {
        Tables result;
        auto* table = &result[""];
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            line = trim(strip_comment(line));
            if (line.empty()) continue;
            if (line.front() == '[' && line.back() == ']') {
                const auto key = trim(line.substr(1, line.size() - 2));
                if (!identifier(key) || result.count(key)) throw std::runtime_error("E_PACKAGE_MANIFEST: invalid or duplicate table");
                table = &result[key];
            } else if (!table->emplace(assignment(line)).second) {
                throw std::runtime_error("E_PACKAGE_MANIFEST: duplicate key");
            }
        }
        for (const auto& [tool, wanted] : PathPackageGraph::table(result, "toolchain")) {
            if (!toolchain_table::known_key(tool))
                throw std::runtime_error("E_PACKAGE_MANIFEST: unknown [toolchain] key '" + tool + "'; only attoc and atto are allowed");
            if (!toolchain_table::requirement(quoted(wanted)))
                throw std::runtime_error("E_PACKAGE_MANIFEST: [toolchain]." + tool + " " + std::string(toolchain_table::RequirementHelp));
        }
        return result;
    }
    static const Table& table(const Tables& values, const std::string& key) {
        static const Table empty;
        const auto found = values.find(key);
        return found == values.end() ? empty : found->second;
    }
    static std::string required(const Table& values, const std::string& key) {
        const auto found = values.find(key);
        if (found == values.end()) throw std::runtime_error("E_PACKAGE_MANIFEST: missing " + key);
        return quoted(found->second);
    }
    static std::vector<std::string> string_array(std::string value) {
        if (value.size() < 2 || value.front() != '[' || value.back() != ']')
            throw std::runtime_error("E_PACKAGE_MANIFEST: expected string array");
        value = trim(value.substr(1, value.size() - 2));
        std::vector<std::string> values;
        if (!value.empty()) for (auto& part : split(value, ',')) values.push_back(quoted(trim(part)));
        return values;
    }
    static void require_relative(std::string_view value) {
        if (value.empty() || value.size() > 4096) throw std::runtime_error("E_PACKAGE_PATH: invalid relative path");
        for (const auto& part : split(value, '/')) {
            if (part.empty() || part == "." || part == ".." || !std::all_of(part.begin(), part.end(), [](char ch) {
                return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
            })) throw std::runtime_error("E_PACKAGE_PATH: invalid relative component");
        }
    }
    static std::filesystem::path dependency_directory(std::filesystem::path base, std::string value) {
        if (value.rfind("./", 0) == 0) value.erase(0, 2);
        while (value.rfind("../", 0) == 0) {
            if (base == base.root_path()) throw std::runtime_error("E_PACKAGE_PATH: traversal beyond filesystem root");
            base = base.parent_path();
            value.erase(0, 3);
        }
        require_relative(value);
        project_root_import_detail::require_exact_spelling(base, std::filesystem::path(value));
        for (const auto& part : std::filesystem::path(value)) {
            base /= part;
            if (std::filesystem::is_symlink(std::filesystem::symlink_status(base)))
                throw std::runtime_error("E_PACKAGE_PATH: symlink dependency directory denied");
        }
        return base;
    }
    static std::string read_manifest(const std::filesystem::path& manifest) {
        project_root_import_detail::require_exact_spelling(manifest.parent_path(), manifest.filename());
        if (std::filesystem::symlink_status(manifest).type() != std::filesystem::file_type::regular)
            throw std::runtime_error("E_PACKAGE_MISSING: package manifest must be a regular non-symlink file");
        const auto raw = manifest.string();
        const auto expected = capture_source_identity(raw.c_str(), MaxManifest, "E_PACKAGE_MANIFEST: byte budget exceeded");
        auto bytes = read_regular_source(raw.c_str(), MaxManifest, "E_PACKAGE_MANIFEST: byte budget exceeded", nullptr, &expected);
        require_valid_source_utf8(bytes);
        return bytes;
    }
    static Package parse_package(const std::filesystem::path& directory, const Tables& manifest) {
        Package package;
        package.directory = directory;
        const auto& identity = table(manifest, "package");
        package.name = required(identity, "name");
        if (!scoped_name(package.name) || identity.size() != 2 || !version(required(identity, "version")))
            throw std::runtime_error("E_PACKAGE_MANIFEST: invalid scoped package name or version");
        for (const auto& [name, values] : manifest) {
            (void)values;
            if (name != "" && name != "package" && name != "project" && name != "source" && name != "entrypoints" &&
                    name != "dependencies" && name != "namespaces" && name != "exports" && name != "toolchain")
                throw std::runtime_error("E_PACKAGE_MANIFEST: unsupported table");
        }
        for (const auto& [name, value] : table(manifest, "dependencies")) {
            if (!scoped_name(name)) throw std::runtime_error("E_PACKAGE_MANIFEST: invalid dependency name");
            if (value.size() < 2 || value.front() != '{' || value.back() != '}')
                throw std::runtime_error("E_PACKAGE_VERSION_UNSUPPORTED: only declared path dependencies implemented");
            auto [key, path] = assignment(value.substr(1, value.size() - 2));
            if (key != "path") throw std::runtime_error("E_PACKAGE_MANIFEST: expected inline path dependency");
            path = quoted(path);
            (void)dependency_directory(directory, path);
            package.dependencies.emplace(name, path);
        }
        std::set<std::string> sources;
        for (const auto& [name, value] : table(manifest, "namespaces")) {
            const auto components = split(name, '.');
            if (!std::all_of(components.begin(), components.end(), identifier))
                throw std::runtime_error("E_PACKAGE_NAMESPACE: invalid namespace name");
            auto source = quoted(value);
            if (!source.empty() && source.back() == '/') source += "namespace.atto";
            require_relative(source);
            if (std::filesystem::path(source).extension() != ".atto" || !sources.insert(source).second)
                throw std::runtime_error("E_PACKAGE_NAMESPACE: expected distinct .atto namespace entry");
            package.namespaces.emplace(name, source);
        }
        for (const auto& [name, value] : table(manifest, "exports")) {
            require_relative(name);
            auto ns = quoted(value);
            if (ns == "default" || !package.namespaces.count(ns))
                throw std::runtime_error("E_PACKAGE_NAMESPACE: unknown exported namespace");
            package.exports.emplace(name, ns);
        }
        for (const auto& [key, value] : table(manifest, "source")) {
            if (key == "roots") for (auto path : string_array(value)) {
                if (path != ".") require_relative(path);
                package.source_roots.push_back((directory / path).lexically_normal());
            } else if (key != "import_paths" || !string_array(value).empty()) {
                throw std::runtime_error("E_PACKAGE_MANIFEST: ambient import path authority unsupported");
            }
        }
        if (package.source_roots.empty()) package.source_roots.push_back(directory);
        return package;
    }
    /// `active` holds the packages that the walk is in, from the root down.
    /// Packages may depend on each other: each dependency that leads back to an
    /// active package adds one way round to `cycles_`.
    void visit(Package package, std::vector<std::string>& active) {
        const auto existing = packages_.find(package.name);
        if (existing != packages_.end()) {
            if (existing->second.directory != package.directory)
                throw std::runtime_error("E_PACKAGE_DUPLICATE: package name resolves to multiple roots");
            return meet_again(package.name, active);
        }
        if (packages_.size() >= 128) throw std::runtime_error("E_PACKAGE_LIMIT: too many packages");
        const auto name = package.name;
        const auto [it, added] = packages_.emplace(name, std::move(package));
        (void)added;
        active.push_back(name);
        for (const auto& [dependency, path] : it->second.dependencies) {
            const auto directory = dependency_directory(it->second.directory, path);
            const auto known = names_.find(directory);
            if (known != names_.end()) {
                if (known->second != dependency) throw std::runtime_error("E_PACKAGE_NAME: dependency identity differs from manifest");
                meet_again(dependency, active);
                continue;
            }
            auto target = parse_package(directory, tables(read_manifest(directory / ".atto.pkg.toml")));
            if (target.name != dependency) throw std::runtime_error("E_PACKAGE_NAME: dependency identity differs from manifest");
            names_.emplace(directory, target.name);
            visit(std::move(target), active);
        }
        active.pop_back();
    }
    /// A dependency on a package that the walk has already reached.
    void meet_again(const std::string& name, const std::vector<std::string>& active) {
        if (!active.empty() && active.back() == name)
            throw std::runtime_error("E_PACKAGE_CYCLE: '" + name + "' depends on itself");
        auto from = std::find(active.begin(), active.end(), name);
        if (from == active.end()) return;
        std::string way;
        for (; from != active.end(); ++from) way += *from + " -> ";
        cycles_.push_back(way + name);
    }
    const Package* owner(const std::filesystem::path& path) const {
        const Package* result = nullptr;
        for (const auto& [name, package] : packages_) {
            (void)name;
            if (project_root_import_detail::strict_descendant(package.directory, path) &&
                    (!result || package.directory.native().size() > result->directory.native().size())) result = &package;
        }
        return result;
    }
public:
    static std::optional<PathPackageGraph> discover(const std::filesystem::path& source) {
        for (auto directory = source.parent_path(); !directory.empty(); directory = directory.parent_path()) {
            const auto marker = project_root_import_detail::package_manifest_in(directory);
            if (!marker.empty()) {
                if (marker.filename() != ".atto.pkg.toml") return std::nullopt;
                const auto text = read_manifest(marker);
                if (text.find("[package]") == std::string::npos && text.find("[dependencies]") == std::string::npos &&
                        text.find("[toolchain]") == std::string::npos)
                    return std::nullopt;
                const auto manifest = tables(text);
                const auto& identity = table(manifest, "package");
                const auto name = identity.find("name");
                if (name == identity.end() || quoted(name->second).empty() || quoted(name->second).front() != '@') {
                    if (manifest.count("dependencies")) throw std::runtime_error("E_PACKAGE_MANIFEST: declared dependencies need scoped package identity");
                    return std::nullopt;
                }
                PathPackageGraph graph;
                std::vector<std::string> active;
                auto root = parse_package(directory, manifest);
                graph.root_name_ = root.name;
                graph.visit(std::move(root), active);
                return graph;
            }
            if (project_root_import_detail::exists_marker(directory / ".oreslangc.cfg.toml") || directory == directory.root_path()) break;
        }
        return std::nullopt;
    }
    /// One line for each way round. They compile, but the registry refuses such packages.
    std::vector<std::string> warnings() const {
        std::vector<std::string> lines;
        for (const auto& way : cycles_)
            lines.push_back("warning: W_PACKAGE_CYCLE: " + way + "; packages that depend on each other cannot be published");
        return lines;
    }
    /// The `default` entry of a `[package]` manifest, or an empty string.
    /// Nothing for an older project manifest, which has no folder namespaces.
    static std::optional<std::string> package_default_entry(const std::filesystem::path& directory) {
        const auto marker = project_root_import_detail::package_manifest_in(directory);
        if (marker.empty()) return std::nullopt;
        const auto manifest = tables(read_manifest(marker));
        if (!manifest.count("package")) return std::nullopt;
        const auto& namespaces = table(manifest, "namespaces");
        const auto entry = namespaces.find("default");
        if (entry == namespaces.end()) return std::string();
        const auto source = quoted(entry->second);
        return source.empty() || source.back() != '/' ? source : source + "namespace.atto";
    }
    bool is_dependency_source(const std::filesystem::path& source) const {
        const auto* package = owner(source);
        return package && package->name != root_name_;
    }
    bool same_owner(const std::filesystem::path& left, const std::filesystem::path& right) const {
        return owner(left) == owner(right);
    }
    void require_source(const std::filesystem::path& source) const {
        const auto* package = owner(source);
        if (!package || !std::any_of(package->source_roots.begin(), package->source_roots.end(), [&](const auto& root) {
                return project_root_import_detail::strict_descendant(root, source);
            })) throw std::runtime_error("E_PACKAGE_SOURCE_ROOT: source lies outside declared roots");
    }
    std::optional<std::string> namespace_for(const std::filesystem::path& source) const {
        const auto* package = owner(source);
        if (!package) return std::nullopt;
        for (const auto& [name, path] : package->namespaces)
            if (package->directory / path == source) return name;
        return std::nullopt;
    }
    std::filesystem::path resolve(const std::filesystem::path& importer, const std::string& selector) const {
        const auto slash = selector.find('/');
        if (slash == selector.npos) throw std::runtime_error("E_PACKAGE_NAMESPACE: module selector requires an exported subpath");
        const auto name = selector.substr(0, slash), subpath = selector.substr(slash + 1);
        const auto* importing = owner(importer);
        if (!importing || !scoped_name(name) || !importing->dependencies.count(name))
            throw std::runtime_error("E_PACKAGE_UNDECLARED: package dependency is not declared");
        require_relative(subpath);
        const auto& target = packages_.at(name);
        const auto exported = target.exports.find(subpath);
        if (exported == target.exports.end()) throw std::runtime_error("E_PACKAGE_NAMESPACE: subpath is not exported");
        const auto& relative = target.namespaces.at(exported->second);
        project_root_import_detail::require_exact_spelling(target.directory, relative);
        const auto spelled = target.directory / relative;
        const auto physical = std::filesystem::canonical(spelled);
        if (physical != spelled) throw std::runtime_error("E_PACKAGE_PATH: symlink source path denied");
        project_root_import_detail::reject_nested_package(target.directory, physical);
        if (!std::any_of(target.source_roots.begin(), target.source_roots.end(), [&](const auto& root) {
                return project_root_import_detail::strict_descendant(root, physical);
            })) throw std::runtime_error("E_PACKAGE_SOURCE_ROOT: source lies outside declared roots");
        return physical;
    }
};
}
