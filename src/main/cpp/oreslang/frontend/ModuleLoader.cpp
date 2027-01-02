#include "oreslang/frontend/ArraySignatures.hpp"
#include "oreslang/frontend/ModuleLoader.hpp"
#include "oreslang/frontend/CoreLibrarySources.hpp"
#include "oreslang/frontend/CounterParser.hpp"
#include "oreslang/frontend/ImportPathVariables.hpp"
#include "oreslang/frontend/ProjectRootImport.hpp"
#include "oreslang/frontend/PathPackageGraph.hpp"
#include "oreslang/frontend/ScalarExtensionMethods.hpp"
#include "ImportCycleWarnings.hpp"
#include <algorithm>
#include <iostream>
#include <cstdlib>
#include "oreslang/types/NativeSumTypes.hpp"
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace oreslang {
namespace {
namespace fs = std::filesystem;
constexpr std::size_t max_bytes = 8u * 1024u * 1024u;
constexpr std::size_t max_units = 128, max_depth = 32;
struct Unit {
    fs::path path;
    SourceIdentity identity;
    Program program;
    std::vector<counter::Token> counter_body;
    std::string prefix;
    bool compiler_owned_library = false;
    std::optional<std::string> package_namespace;
    frontend::CompilerLibraryTier compiler_library_tier =
        frontend::CompilerLibraryTier::Core;
    std::uint32_t admitted_core_provider_bits = 0;
    frontend::CoreClosureRequirements core_closure{};
    bool core_closure_complete = false;
    std::unordered_map<std::string, std::size_t> dependencies;
    std::unordered_map<std::string, std::pair<std::size_t, std::string>> class_imports;
    // local name -> (unit index, pub function name) from `import fnc`.
    std::unordered_map<std::string, std::pair<std::size_t, std::string>> function_imports;
    // `import extension`, active in this file only.
    struct ExtensionImport {
        std::string local_name;
        std::size_t unit;
        std::string method;
        std::size_t offset;
    };
    std::vector<ExtensionImport> extension_imports;
    // Declaration identities stay immutable while ASTs are moved/qualified.
    std::unordered_map<std::string, std::unordered_map<std::size_t, bool>> functions;
    std::unordered_map<std::string, const HttpResponseForwarder*> http_response_forwarders;
    std::unordered_set<std::string> classes;
    std::unordered_map<std::string, bool> class_exports;
    std::unordered_map<std::string, bool> constructor_exports;
    // Declared inside another unit's file, so nothing outside that file sees it.
    bool inline_module = false;
};
struct InlineUnit { std::string name; Program program; };
class Loader {
    frontend::ImportEdges import_edges;
    std::vector<std::unique_ptr<Unit>> units;
    std::size_t bytes = 0, read_bytes = 0, edges = 0;
    std::unordered_map<std::string, std::size_t> paths;
    // Environment values are snapshotted on first use for the duration of
    // this compiler invocation; source import resolution never runs a shell.
    std::unordered_map<std::string, std::optional<std::string>> import_environment;
    bool owned, scalar_loop, host, foreign_i64_granted;
    int language_version = 0;
    bool stable_local_scalar_modules = false;
    std::uint32_t root_provider_bits = 0;
    std::optional<frontend::PathPackageGraph> package_graph;
public:
    Loader(bool owned, bool scalar_loop, bool host,
           std::uint32_t admitted_provider_bits, bool foreign_grant, int language_version,
           bool stable_local_scalar_modules)
        : owned(owned), scalar_loop(scalar_loop), host(host), foreign_i64_granted(foreign_grant),
          language_version(language_version), stable_local_scalar_modules(stable_local_scalar_modules),
          root_provider_bits(admitted_provider_bits) {}
    Program run(const std::string& path, std::string text, SourceIdentity identity) {
        read_bytes = text.size();
        package_graph = frontend::PathPackageGraph::discover(fs::canonical(path));
        visit(fs::canonical(path), std::move(text), identity, 0, false,
              frontend::CompilerLibraryTier::Core, root_provider_bits);
        // Defense in depth: the old module linker must never silently ignore
        // namespace AST records if a future parser starts admitting them.
        // Authenticated package-source ownership and typed namespace call
        // lowering have not been connected to this executable path.
        for (const auto& unit : units) {
            if (!unit->program.namespace_imports.empty())
                fail(*unit, "NAMESPACE_RUNTIME_BACKEND_UNSUPPORTED: native loader requires verified v2 namespace package linking");
        }
        if (stable_local_scalar_modules) {
            // Restricted local source graph, not a package lock or verified
            // namespace interface. Reject ambiguous module ownership before
            // changing any physical names. Standalone provider compilation
            // already emits module.member symbols in this exact ABI slice.
            if (!host || owned || scalar_loop || foreign_i64_granted ||
                    units.size()<2 || !units.front()->program.module.empty())
                fail(*units.front(), "stable local scalar modules require an unwrapped hosted consumer");
            std::unordered_set<std::string> module_names;
            for (std::size_t index=0; index<units.size(); ++index) {
                auto& unit=*units[index];
                auto& p=unit.program;
                if (unit.compiler_owned_library || !p.namespace_name.empty() ||
                    !p.namespace_imports.empty() || !p.classes.empty() ||
                    !p.actors.empty() || !p.sum_types.empty() ||
                    !p.generators.empty() || !p.cooperative_loops.empty() ||
                    !p.contracts.empty() || !p.conforms.empty() ||
                    !p.type_only_declarations.empty() ||
                    !p.type_constraint_descriptors.empty() || p.pointer_int_plan ||
                    !p.inverted_structs.empty() || p.inverted_main ||
                    p.functions.size()!=1)
                    fail(unit, "stable local scalar module profile only admits one scalar function per unit");
                const auto& fn=p.functions.front();
                if (!fn.exported || fn.foreign_import || fn.returns_void ||
                    fn.return_type!=ScalarType::I64 || !fn.parameters.empty() ||
                    !fn.generic_parameters.empty() || !fn.return_class.empty() ||
                    !fn.return_sum.empty() || fn.async_source_i64 ||
                    fn.has_declared_effects || !fn.source_tasks.empty() ||
                    !fn.future_pipelines.empty() || !fn.c_export_u32_symbol.empty())
                    fail(unit, "stable local scalar module profile requires public synchronous i64()");
                if (!index) {
                    if (fn.name!="main") fail(unit, "stable local scalar consumer requires main");
                    for (const auto& imp:p.imports)
                        if (imp.selected_class || imp.selected_function || imp.selected_extension)
                            fail(unit, "stable local scalar profile requires direct module imports");
                    continue;
                }
                if (!p.imports.empty() || p.module.empty() ||
                    fn.name=="main" || !module_names.insert(p.module).second)
                    fail(unit, "stable local scalar profile rejects nested imports or duplicate module identity");
                unit.prefix=p.module+".";
            }
        }
        for (std::size_t index = 0; index < units.size(); ++index) lower_extension_calls(index);
        if (units.size() == 1) {
            auto root = std::move(units.front()->program);
            root.foreign_i64_granted = foreign_i64_granted;
            resolve_and_validate_program(root);
            return root;
        }
        // M1 FFI admits no module imports: imported symbol qualification and
        // trust provenance must be separately proved before any linkage.
        for (const auto& unit : units)
            for (const auto& fn : unit->program.functions)
                if (fn.foreign_import)
                    throw std::runtime_error("foreign FFI imports require one standalone source unit");
        Program linked;
        if (!units.front()->counter_body.empty()) {
            if (units.size() != 3 || !host || owned || scalar_loop || foreign_i64_granted ||
                    language_version || stable_local_scalar_modules)
                fail(*units.front(), "counter program requires ordinary hosted AOT");
            const Unit* library = nullptr;
            const Unit* core = nullptr;
            for (const auto& unit : units) {
                if (!unit->compiler_owned_library) continue;
                if (unit->path == "@atto.std/sharded_counter.atto") library = unit.get();
                if (unit->path == "@atto.core/counter_math.atto") core = unit.get();
            }
            if (!library || !core || library->counter_body.empty())
                fail(*units.front(), "counter modules must be compiler-owned");
            auto plan = std::make_shared<counter::Plan>();
            plan->core_prefix = core->prefix;
            counter::Checker(library->counter_body, true, library->program,
                             plan->library, core->program).read_library(plan->library);
            plan->main = counter::Checker(units.front()->counter_body, false, units.front()->program,
                                          plan->library, core->program).read_main();
            linked.counter_plan = std::move(plan);
        }
        linked.module = units.front()->program.module;
        linked.namespace_name = units.front()->program.namespace_name;
        linked.linked_units = units.size();
        for (std::size_t index = 0; index < units.size(); ++index) {
            auto& unit = *units[index];
            // The current linker transports ordinary scalar/class/actor
            // declarations only. An inverted owner must never disappear
            // while imported source units are combined.
            if (unit.program.protocol_guest)
                fail(unit, "E_PROTOCOL_GUEST: a protocol guest main requires standalone source");
            if (!unit.program.inverted_structs.empty() || unit.program.inverted_main)
                fail(unit, "DOP_INVERTED_CROSS_UNIT_UNSUPPORTED: linked inverted owner needs checked schema/owner identity");
            // A file-scoped `use namespace foo;` header is source metadata,
            // NOT `import namespace`, package federation, or a module wrapper.
            // Admit it only for already-supported explicit file imports: functions,
            // and the classes and structs of an imported file, whose identity is
            // the file they are declared in. Actor state and type/package ownership
            // still need verified namespace v2 linkage and must fail closed here.
            if (!unit.package_namespace && !unit.program.namespace_name.empty() &&
                    (!unit.program.module.empty() ||
                     (index == 0 && !unit.program.classes.empty()) ||
                     !unit.program.actors.empty() ||
                     !unit.program.sum_types.empty() ||
                     !unit.program.contracts.empty() ||
                     !unit.program.conforms.empty() ||
                     !unit.program.type_only_declarations.empty() ||
                     !unit.program.type_constraint_descriptors.empty())) {
                fail(unit, "NAMESPACE_FUNCTION_ONLY: linked source namespace supports only plain top-level fnc, class and struct declarations");
            }
            if (!unit.program.type_only_declarations.empty() ||
                    !unit.program.type_constraint_descriptors.empty()) {
                fail(unit,
                    "native linked type-only declarations require checked cross-unit type identity lowering");
            }
            if (!unit.program.contracts.empty() || !unit.program.conforms.empty())
                fail(unit, "native linked contract conformance requires checked cross-unit contract identity lowering");
            // An init hook has observable ordering/once-only behavior in Java.
            // Never silently treat it as an ordinary never-called function.
            if (unit.functions.count("init")) fail(unit, "native module init hook requires initialization lowering");
            if (!unit.program.cooperative_loops.empty())
                fail(unit, "native linked suspend functions require module continuation lowering");
            if (index && std::any_of(unit.program.actors.begin(), unit.program.actors.end(),
                    [&](const ActorDecl& actor) {
                        return unit.program.module.empty() || actor.ingress != ActorIngress::MailString ||
                               !actor.claims_http_exchange || !actor.http_response;
                    }))
                fail(unit, "native imported actor declarations require typed module actor placement lowering");
            for (const auto& forwarder : unit.program.http_response_forwarders)
                binding_name(unit, forwarder.name);
            for (const auto& source_type : unit.program.sum_types) {
                auto type = source_type;
                if (!type.value_class.empty()) {
                    type.value_class = class_type(unit, type.value_class);
                    type.name = native_sum_name(type.kind, type.value_type, type.error_type, type.trap_error, type.value_class);
                }
                try { merge_native_sum_descriptor(linked.sum_types, type); }
                catch (const std::runtime_error& error) { fail(unit, error.what()); }
            }
            for (auto& fn : unit.program.functions) {
                qualify_function(unit, fn);
                fn.name = unit.prefix + fn.name;
                // Keep public source members inside the linked unit. The
                // separately selected stable scalar profile retains its ABI.
                fn.native_internal = index && (!fn.exported || unit.inline_module ||
                    (unit.program.module_exported && !stable_local_scalar_modules));
                linked.functions.push_back(std::move(fn));
            }
            for (auto& cls : unit.program.classes) {
                binding_name(unit, cls.name);
                for (const auto& name : cls.constructor_parameters) binding_name(unit, name);
                for (auto& field : cls.fields) {
                    if (!field.class_name.empty()) field.class_name = class_type(unit, field.class_name);
                    if (!field.shared_class.empty()) field.shared_class = class_type(unit, field.shared_class);
                    if (!field.sum_type.empty()) field.sum_type = sum_type(unit, field.sum_type);
                    if (!field.array_record_class.empty()) field.array_record_class = class_type(unit, field.array_record_class);
                    expression(unit, field.initializer_expression.get());
                }
                cls.name = unit.prefix + cls.name;
                if (!cls.constructor_check.empty())
                    cls.constructor_check = unit.prefix + cls.constructor_check;
                linked.classes.push_back(std::move(cls));
            }
            // Root actors may call statically imported scalar helpers. Their
            // state/capability identities remain in the ordinary actor ABI.
            for (auto& actor : unit.program.actors) {
                if (!actor.http_body_binding.empty()) binding_name(unit, actor.http_body_binding);
                for (auto& field : actor.fields) {
                    binding_name(unit, field.name);
                    expression(unit, field.initializer.get());
                }
                std::function<void(ActorStateAction&)> qualify_state_action = [&](ActorStateAction& action) {
                    expression(unit, action.expression.get());
                    for (auto& child : action.then_actions) qualify_state_action(child);
                    for (auto& child : action.else_actions) qualify_state_action(child);
                };
                for (auto& guard : actor.state_guards) {
                    if (!guard.result_binding.empty()) binding_name(unit, guard.result_binding);
                    for (auto& action : guard.actions) qualify_state_action(action);
                    expression(unit, guard.result.get());
                }
                for (auto& header : actor.http_header_writes) {
                    expression(unit, header.name.get());
                    expression(unit, header.value.get());
                }
                if (actor.http_response) {
                    resolve_http_response_forwarder(unit, *actor.http_response);
                    expression(unit, actor.http_response->status.get());
                    expression(unit, actor.http_response->content_type.get());
                    expression(unit, actor.http_response->body.get());
                }
                qualify_function(unit, actor.on_message);
                if (actor.http_response && !unit.program.module.empty())
                    actor.qualified_http_name = unit.program.module + "." + actor.name;
                if (index) actor.name = unit.prefix + actor.name;
                if (actor.on_start) qualify_function(unit, *actor.on_start);
                linked.actors.push_back(std::move(actor));
            }
        }
        resolve_and_validate_program(linked);
        for (const auto& warning : frontend::import_cycle_warnings(import_edges))
            std::cerr << warning << '\n';
        return linked;
    }
private:
    [[noreturn]] static void fail(const Unit& unit, const std::string& reason) {
        throw std::runtime_error(unit.path.string() + ": " + reason);
    }
    // The class that `name` means in `unit`, or null. Visibility and
    // construction rights are checked by class_type.
    const ClassDecl* class_declaration(const Unit& unit, const std::string& name) const {
        const auto find = [](const Unit& target, const std::string& wanted) -> const ClassDecl* {
            for (const auto& cls : target.program.classes)
                if (cls.name == wanted) return &cls;
            return nullptr;
        };
        const auto imported = unit.class_imports.find(name);
        if (imported != unit.class_imports.end())
            return find(*units[imported->second.first], imported->second.second);
        if (const auto* own = find(unit, name)) return own;
        const auto dot = name.rfind('.');
        const auto dependency = dot == std::string::npos
            ? unit.dependencies.end() : unit.dependencies.find(name.substr(0, dot));
        return dependency == unit.dependencies.end()
            ? nullptr : find(*units[dependency->second], name.substr(dot + 1));
    }
    // The package folder of a file and its namespace there. A file without a
    // `use namespace` header is in the namespace of its folder, whose name is
    // its path in the package. Without a manifest, the package is the folder
    // of the entry file. Nothing if the file shares its namespace with no other.
    std::optional<std::pair<fs::path, std::string>> file_namespace(const Unit& unit) const {
        const auto& declared = unit.program.namespace_name;
        if (unit.compiler_owned_library)
            return declared.empty() ? std::nullopt : std::make_optional(std::make_pair(fs::path{}, declared));
        auto root = unit.path.parent_path();
        while (!project_root_import_detail::has_package_marker(root) && root != root.root_path())
            root = root.parent_path();
        const bool packaged = project_root_import_detail::has_package_marker(root);
        if (!packaged) root = units.front()->path.parent_path();
        if (!declared.empty()) return std::make_pair(root, declared);
        const auto file = unit.path.lexically_relative(root);
        if (packaged) {
            const auto entry = frontend::PathPackageGraph::package_default_entry(root);
            if (!entry) return std::nullopt;
            if (*entry == file.generic_string()) return std::make_pair(root, std::string());
        }
        std::string name;
        for (const auto& folder : file.parent_path()) {
            if (folder == "..") return std::nullopt;
            name += (name.empty() ? "" : ".") + folder.string();
        }
        std::replace(name.begin(), name.end(), '-', '_');
        return std::make_pair(root, name);
    }
    // Every file is loaded, so imported declarations can type a receiver.
    void lower_extension_calls(std::size_t index) {
        auto& unit = *units[index];
        if (!unit.program.scalar_extensions.deferred) return;
        scalar_extensions::Imports visible;
        const auto see_class = [&](const Unit& target, const std::string& local, const std::string& name) {
            for (const auto& cls : target.program.classes)
                if (cls.name == name) visible.classes.emplace(local, &cls);
            for (const auto& fn : target.program.functions)
                if (fn.method_owner == name && fn.name.rfind(name + ".", 0) == 0)
                    visible.functions[local + fn.name.substr(name.size())].push_back(&fn);
        };
        const auto see_function = [&](const Unit& target, const std::string& local, const std::string& name) {
            for (const auto& fn : target.program.functions)
                if (fn.name == name && fn.method_owner.empty()) visible.functions[local].push_back(&fn);
            for (const auto& sum : target.program.sum_types)
                if (sum.value_class.empty()) visible.sums.push_back(sum);
        };
        std::unordered_map<const void*, const Unit*> declared_in;
        for (const auto& other : units) {
            for (const auto& cls : other->program.classes) declared_in.emplace(&cls, other.get());
            for (const auto& fn : other->program.functions) {
                declared_in.emplace(&fn, other.get());
                if (fn.method_owner.empty()) continue;
                if (const auto* cls = class_declaration(*other, fn.method_owner))
                    visible.methods[cls].push_back(&fn);
            }
        }
        for (const auto& [name, extension] : unit.program.scalar_extensions.declared) {
            const auto& self = scalar_extensions::declaration(unit.program, name)->parameters.front();
            const auto* cls = self.class_name.empty() ? nullptr : class_declaration(unit, self.class_name);
            if (!cls) continue;
            const auto own = file_namespace(unit);
            if (!own || own != file_namespace(*declared_in.at(cls))) continue;
            fail(unit, "E_EXTENSION_OWNED: " + std::string(cls->is_struct ? "struct" : "class") + " '" +
                 self.class_name + "' is declared in this file's own namespace" +
                 (unit.program.namespace_name.empty()
                     ? ", which files without a 'use namespace' header share with their folder"
                     : " '" + unit.program.namespace_name + "'") +
                 " at byte " + std::to_string(extension.offset));
        }
        visible.foreign_class = [&](const void* declaration, const std::string& name) {
            const auto found = declared_in.find(declaration);
            return found == declared_in.end() ? nullptr : class_declaration(*found->second, name);
        };
        for (const auto& [local, source] : unit.function_imports)
            see_function(*units[source.first], local, source.second);
        for (const auto& [local, source] : unit.class_imports)
            see_class(*units[source.first], local, source.second);
        for (const auto& [local, dependency] : unit.dependencies) {
            const auto& target = *units[dependency];
            for (const auto& [name, arities] : target.functions) see_function(target, local + "." + name, name);
            for (const auto& [name, extension] : target.program.scalar_extensions.declared)
                see_function(target, local + "." + name, scalar_extensions::function_name(name));
            for (const auto& name : target.classes) see_class(target, local + "." + name, name);
        }
        for (const auto& imported : unit.extension_imports) {
            const auto method = scalar_extensions::function_name(imported.method);
            // Source cannot spell this name, so it only links the lowered call.
            const auto call_name = "$import" + std::to_string(imported.unit) + method;
            const auto& source = *units[imported.unit];
            const auto* fn = scalar_extensions::declaration(source.program, imported.method);
            visible.extensions[imported.local_name].push_back(
                {call_name, fn, class_declaration(source, fn->parameters.front().class_name), imported.offset});
            unit.function_imports.emplace(call_name, std::make_pair(imported.unit, method));
        }
        try {
            scalar_extensions::CallLowering(unit.program, unit.program.sum_types, std::move(visible)).run();
        } catch (const std::exception& error) {
            if (index == 0) throw;
            fail(unit, error.what());
        }
        unit.program.scalar_extensions.deferred = false;
    }
    void import_extension(Unit& current, const ModuleImport& imported, std::size_t selected) {
        const auto& target = *units[selected];
        const auto& name = imported.selected_module;
        const auto reject = [&](const std::string& reason) {
            fail(current, reason + " at byte " + std::to_string(imported.offset));
        };
        const auto found = target.program.scalar_extensions.declared.find(name);
        if (found == target.program.scalar_extensions.declared.end()) {
            if (target.functions.count(name) || target.classes.count(name))
                reject("E_IMPORT_KIND: '" + name + "' is not an extension method");
            reject("E_UNBOUND: imported file declares no extension method '" + name + "'");
        }
        if (!found->second.exported) reject("E_PRIVATE: extension method '" + name + "' is not pub");
        const auto receiver = [&](std::size_t unit, const std::string& method) -> const Parameter& {
            return scalar_extensions::declaration(units[unit]->program, method)->parameters.front();
        };
        const auto& self = receiver(selected, name);
        current.extension_imports.push_back({imported.local_name, selected, name, imported.offset});
        // Class receivers are compared once every file is loaded.
        if (!self.class_name.empty()) return;
        // Checked again for the local name, which may be an alias.
        const auto shadowing = scalar_extensions::shadowing_error(self.scalar_type, imported.local_name);
        if (!shadowing.empty()) reject(shadowing);
        for (std::size_t i = 0; i + 1 < current.extension_imports.size(); ++i) {
            const auto& other = current.extension_imports[i];
            const auto& formal = receiver(other.unit, other.method);
            if (other.local_name == imported.local_name && formal.class_name.empty() &&
                    formal.scalar_type == self.scalar_type)
                reject("E_DUPLICATE: extension method '" + imported.local_name + "' on " +
                       scalar_extensions::type_name(self.scalar_type) + " is imported twice");
        }
    }
    static bool same_file(SourceIdentity left, SourceIdentity right) {
        return left.valid && right.valid && left.device == right.device && left.inode == right.inode;
    }
    std::size_t visit(fs::path path, std::string text, SourceIdentity identity,
                      std::size_t depth, bool compiler_owned_library,
                      frontend::CompilerLibraryTier compiler_library_tier,
                      std::uint32_t admitted_core_provider_bits) {
        if (depth > max_depth) throw std::runtime_error("native import graph exceeds 32 edges of depth");
        if (units.size() >= max_units) throw std::runtime_error("native import graph exceeds 128 source files");
        if (text.size() > max_bytes - bytes) throw std::runtime_error("native import graph exceeds 8 MiB aggregate source limit");
        bytes += text.size();
        require_valid_source_utf8(text);
        if (text.find("// ores:") != std::string::npos)
            throw std::runtime_error(path.string() + ": native target admission unsupported: ores environment headers require compiler verification");
        auto unit = std::make_unique<Unit>();
        unit->path = std::move(path); unit->identity = identity;
        unit->compiler_owned_library = compiler_owned_library;
        if (package_graph && !compiler_owned_library) {
            package_graph->require_source(unit->path);
            if (!units.empty()) unit->package_namespace = package_graph->namespace_for(unit->path);
        }
        unit->compiler_library_tier = compiler_library_tier;
        unit->admitted_core_provider_bits = admitted_core_provider_bits;
        // Compiler-owned core sources are not guest-authored and retain
        // their existing syntactic contract; project sources share the
        // selected version across the resolved import graph.
        const bool counter_library = compiler_owned_library &&
            unit->path == "@atto.std/sharded_counter.atto";
        if (counter_library && (depth != 1 || units.front()->counter_body.empty()))
            fail(*unit, "counter module requires a direct hosted main import");
        InlineModules inline_modules;
        std::vector<InlineUnit> inline_units;
        const bool admits_inline = !compiler_owned_library && !owned && !scalar_loop &&
            !stable_local_scalar_modules;
        for (;;) {
            try {
            if ((units.empty() && inline_units.empty() || counter_library) &&
                counter::parse_unit(text, counter_library, unit->program, unit->counter_body)) {
                for (const auto& imp : unit->program.imports) {
                    const auto* dependency = frontend::find_compiler_library_source(imp.path);
                    if (!dependency || imp.selected_class || imp.selected_function ||
                        (dependency->unit_id != "@atto.core/counter_math.atto" &&
                         (counter_library || dependency->unit_id != "@atto.std/sharded_counter.atto")))
                        fail(*unit, "counter profile requires compiler-owned counter modules");
                }
            } else {

                unit->program = parse_unresolved_program(
                text, owned, scalar_loop, false,
                unit->compiler_owned_library ? 0 : language_version,
                /*relative_import_unit=*/!units.empty(),
                /*legacy_source=*/unit->path.extension() == ".ores",
                unit->package_namespace.has_value(),
                admits_inline ? &inline_modules : nullptr);
                }
            }
            catch (const std::exception& error) {
                // Preserve historical diagnostics for a standalone entry unit.
                if (units.empty()) throw;
                fail(*unit, error.what());
            }
            if (!inline_modules.leading) break;
            const auto name = unit->program.module;
            if (std::find(inline_modules.bound.begin(), inline_modules.bound.end(), name) !=
                    inline_modules.bound.end())
                fail(*unit, "duplicate module '" + name + "'");
            if (units.size() + inline_units.size() + 1 >= max_units)
                throw std::runtime_error("native import graph exceeds 128 source files");
            inline_units.push_back({name, std::move(unit->program)});
            inline_modules.bound.push_back(name);
            // Blank the module but keep its line breaks, so later errors still
            // point at the right byte and line of the file.
            for (auto at = inline_modules.leading->begin; at < inline_modules.leading->end; ++at)
                if (text[at] != '\n' && text[at] != '\r') text[at] = ' ';
        }
        if (unit->package_namespace &&
                (unit->program.namespace_name != *unit->package_namespace || !unit->program.module_exported))
            fail(*unit, "E_PACKAGE_NAMESPACE: exported module requires its declared namespace and public module");
        return admit(std::move(unit), depth, std::move(inline_units));
    }
    std::size_t admit(std::unique_ptr<Unit> unit, std::size_t depth,
                      std::vector<InlineUnit> inline_units) {
        const auto index = units.size();
        unit->prefix = index ? "__ores_module_" + std::to_string(index) + "." : "";
        if (unit->compiler_owned_library) {
            unit->core_closure =
                frontend::infer_core_closure_requirements(unit->program);
            // Hosted std units may perform host I/O; only core/alloc units
            // must prove a freestanding provider closure.
            if (unit->compiler_library_tier != frontend::CompilerLibraryTier::Std &&
                    !frontend::core_closure_admitted(
                    unit->core_closure, unit->admitted_core_provider_bits))
                fail(*unit,
                    "compiler-owned library inferred undeclared provider or hosted effect");
        }
        for (const auto& fn : unit->program.functions) {
            auto& arities = unit->functions[fn.name];
            arities.emplace(fn.parameters.size(), fn.exported);
        }
        for (const auto& [name, extension] : unit->program.scalar_extensions.declared)
            for (auto& arity : unit->functions.at(scalar_extensions::function_name(name)))
                arity.second = extension.exported;
        for (const auto& forwarder : unit->program.http_response_forwarders) {
            if (unit->functions.count(forwarder.name) ||
                    !unit->http_response_forwarders.emplace(forwarder.name, &forwarder).second)
                fail(*unit, "ambiguous native HTTP response helper '" + forwarder.name + "'");
        }
        // The native compiler has no once-only startup barrier. Reject the
        // reserved lifecycle hook even for a standalone source file, before
        // the no-import fast path can compile it as an ordinary callable.
        if (unit->functions.count("init"))
            fail(*unit, "native module init hook requires once-only reachable initialization lowering");
        for (const auto& cls : unit->program.classes) {
            unit->classes.insert(cls.name); unit->class_exports.emplace(cls.name, cls.exported);
            unit->constructor_exports.emplace(cls.name, !cls.explicit_constructor || cls.constructor_exported);
        }
        if (!unit->inline_module) paths.emplace(unit->path.string(), index);
        units.push_back(std::move(unit));
        auto& current = *units[index];
        for (std::size_t at = 0; at < inline_units.size(); ++at) {
            auto part = std::make_unique<Unit>();
            part->path = current.path;
            part->inline_module = true;
            part->program = std::move(inline_units[at].program);
            // A module can use the modules above it in the file.
            for (std::size_t above = 0; above < at; ++above)
                part->dependencies.emplace(inline_units[above].name,
                                           current.dependencies.at(inline_units[above].name));
            current.dependencies.emplace(inline_units[at].name, admit(std::move(part), depth, {}));
        }
        if (!current.program.imports.empty() && scalar_loop)
            fail(current, "experimental scalar-loop compilation does not admit module imports");
        for (const auto& imported : current.program.imports) {
            if (++edges > 4096) fail(current, "native import graph exceeds 4096 edges");
            const auto& raw = imported.path;
            std::size_t selected = units.size();
            std::optional<std::string> selected_namespace;

            if (!imported.package_selector && frontend::is_reserved_compiler_library_import(raw)) {
                const auto* library =
                    frontend::find_compiler_library_source(raw, frontend::selected_library_target_os());
                if (!library) {
                    if (frontend::is_reserved_core_import(raw))
                        fail(current,
                            (raw.rfind("ores.core", 0) == 0
                                ? "unknown compiler-owned ores.core module '" :
                                  "unknown compiler-owned atto.core module '") + raw + "'");
                    if (frontend::is_reserved_std_import(raw))
                        fail(current,
                            "unknown compiler-owned atto.std module '" + raw + "' (" +
                            (raw.rfind("atto.std", 0) == 0
                                ? "native atto.std package resolution remains unsupported"
                                : "native ores.std package resolution remains unsupported") +
                            " outside the registry)");
                    fail(current,
                        "unknown compiler-owned atto.alloc module '" + raw +
                        "' (unknown compiler-owned alloc module)");
                }
                if (library->tier == frontend::CompilerLibraryTier::Std && !host)
                    fail(current,
                        "std/* requires a hosted target; freestanding targets admit only core/* and alloc/*");
                if (current.compiler_owned_library &&
                        !frontend::compiler_library_dependency_allowed(
                            current.compiler_library_tier, library->tier))
                    fail(current,
                        current.compiler_library_tier == frontend::CompilerLibraryTier::Core
                            ? (library->tier == frontend::CompilerLibraryTier::Std
                                ? "compiler-owned core modules may not depend on std/*"
                                : "compiler-owned ores.core modules may not depend on alloc/*")
                            : "compiler-owned alloc modules may not depend on std/*");
                const std::string unit_id(library->unit_id);
                const auto known = paths.find(unit_id);
                selected = known == paths.end() ? units.size() : known->second;
                if (selected == index)
                    fail(current, "compiler-owned library module cannot import itself");
                if (selected == units.size()) {
                    if (library->source.size() > max_bytes - read_bytes)
                        fail(current,
                            "native import graph exceeds 8 MiB source read budget");
                    read_bytes += library->source.size();
                    selected = visit(
                        fs::path(unit_id), std::string(library->source),
                        SourceIdentity{}, depth + 1, true, library->tier,
                        library->admitted_provider_bits);
                }
                auto& target = *units[selected];
                if (target.program.module != library->module_name)
                    fail(current,
                        "compiler-owned library registry/module identity mismatch");
                if (!current.compiler_owned_library && !host &&
                        !frontend::core_closure_admitted(
                            target.core_closure, root_provider_bits)) {
                    const auto allocator =
                        frontend::core_provider_bit(
                            frontend::CoreProviderRequirement::Allocator);
                    if ((target.core_closure.provider_bits & allocator) != 0u &&
                            (root_provider_bits & allocator) == 0u)
                        fail(current,
                            "freestanding alloc/* requires an explicit allocator provider");
                    fail(current,
                        "freestanding compiler-owned library closure requires unavailable provider");
                }
                if (current.compiler_owned_library) {
                    if (!target.compiler_owned_library ||
                            !target.core_closure_complete)
                        fail(current,
                            "compiler-owned library import cycle or incomplete closure");
                    current.core_closure =
                        frontend::merge_core_closure_requirements(
                            current.core_closure, target.core_closure);
                    if (current.compiler_library_tier != frontend::CompilerLibraryTier::Std &&
                            !frontend::core_closure_admitted(
                            current.core_closure,
                            current.admitted_core_provider_bits))
                        fail(current,
                            "compiler-owned library transitive provider requirement exceeds admitted providers");
                }
            } else {
                if (current.compiler_owned_library)
                    fail(current,
                        "compiler-owned library modules may import only core/*, alloc/* or std/* (ores.core/* or alloc/*)");
                if (!host)
                    fail(current,
                        "freestanding native imports require compiler-owned ores.core/* modules");

                fs::path dependency;
                if (imported.package_selector) {
                    if (!package_graph)
                        fail(current, "E_PACKAGE_UNDECLARED: no declared package-export graph");
                    try {
                        dependency = package_graph->resolve(current.path, raw);
                        selected_namespace = package_graph->namespace_for(dependency);
                        if (!selected_namespace)
                            fail(current, "E_PACKAGE_NAMESPACE: selected export has no namespace identity");
                    } catch (const std::exception& error) { fail(current, error.what()); }
                } else {
                    if (package_graph && package_graph->is_dependency_source(current.path) && raw.find("${") != std::string::npos)
                        fail(current, "E_PACKAGE_PATH: dependency imports cannot use ambient environment paths");
                    std::string resolved_raw;
                    try {
                        resolved_raw = frontend::expand_static_import_path(
                            raw, [&](std::string_view name) -> std::optional<std::string> {
                                const std::string key(name);
                                if (const auto found = import_environment.find(key);
                                        found != import_environment.end())
                                    return found->second;
                                std::optional<std::string> value;
                                if (const char* current = std::getenv(key.c_str()))
                                    value = std::string(current);
                                return import_environment.emplace(key, std::move(value)).first->second;
                            });
                    } catch (const std::exception& error) {
                        fail(current, error.what());
                    }
                    if (resolved_raw.rfind("https://", 0) == 0 ||
                            resolved_raw.rfind("http://", 0) == 0)
                        fail(current, "remote imports require locked Zed URL admission (not implemented)");
                    // A compiler env variable cannot silently smuggle file://,
                    // java:, ftp:, or another URI scheme into a local import.
                    const auto colon = resolved_raw.find(':');
                    if (colon != std::string::npos && colon > 0) {
                        const auto first = static_cast<unsigned char>(resolved_raw[0]);
                        bool scheme = (first >= 'a' && first <= 'z') ||
                                      (first >= 'A' && first <= 'Z');
                        for (std::size_t i = 1; scheme && i < colon; ++i) {
                            const auto ch = static_cast<unsigned char>(resolved_raw[i]);
                            scheme = (ch >= 'a' && ch <= 'z') ||
                                     (ch >= 'A' && ch <= 'Z') ||
                                     (ch >= '0' && ch <= '9') ||
                                     ch == '+' || ch == '.' || ch == '-';
                        }
                        if (scheme)
                            fail(current, "unsupported import URI scheme");
                    }
                    if (!resolved_raw.empty() && resolved_raw.front() == '+') {
                        try {
                            dependency = resolve_project_root_import(
                                current.path, resolved_raw,
                                [](const fs::path& manifest) {
                                    const auto manifest_path = manifest.string();
                                    const auto expected_manifest = capture_source_identity(
                                        manifest_path.c_str(), 64u * 1024u,
                                        "native package manifest exceeds 64 KiB");
                                    auto bytes = read_regular_source(
                                        manifest_path.c_str(), 64u * 1024u,
                                        "native package manifest exceeds 64 KiB",
                                        nullptr, &expected_manifest);
                                    require_valid_source_utf8(bytes);
                                    return bytes;
                                });
                        } catch (const std::exception& error) {
                            fail(current, error.what());
                        }
                    } else {
                        const fs::path source_path(resolved_raw);
                        const bool absolute_from_env = source_path.is_absolute();
                        if (!absolute_from_env &&
                                resolved_raw.rfind("./", 0) != 0 &&
                                resolved_raw.rfind("../", 0) != 0)
                            fail(current, "native imports require relative ./ or ../, project-root +, or an expanded absolute ${NAME} path");
                        if (absolute_from_env && raw.find("${") == std::string::npos)
                            fail(current, "native absolute imports require explicit ${NAME} interpolation");
                        dependency = project_root_import_detail::resolve_native_source_suffix(
                            // Fold ".." as text: through a symlinked folder the disk
                            // would otherwise choose a different file.
                            absolute_from_env ? source_path
                                : (current.path.parent_path() / source_path).lexically_normal(),
                            current.path.extension() == ".atto");
                        std::error_code error;
                        const fs::path spelled = dependency;
                        dependency = fs::canonical(dependency, error);
                        if (error) fail(current, "cannot resolve native import '" + raw + "'");
                        try {
                            if (absolute_from_env)
                                project_root_import_detail::require_exact_spelling({}, spelled);
                            else
                                project_root_import_detail::require_exact_spelling(
                                    current.path.parent_path(),
                                    project_root_import_detail::resolve_native_source_suffix(spelled, current.path.extension() == ".atto")
                                        .lexically_relative(current.path.parent_path()));
                            project_root_import_detail::enforce_relative_import_package_boundary(
                                current.path, dependency, absolute_from_env);
                        } catch (const std::exception& boundary_error) {
                            fail(current, boundary_error.what());
                        }
                    }

                    if (package_graph && !package_graph->same_owner(current.path, dependency))
                        fail(current, "E_PACKAGE_UNDECLARED: relative import crosses package boundary");
                }
                const auto known = paths.find(dependency.string());
                selected = known == paths.end() ? units.size() : known->second;
                if (selected == index) fail(current, "source file cannot import itself");
                if (selected == units.size()) {
                    const auto dependency_path = dependency.string();
                    const auto expected_child_identity = capture_source_identity(
                        dependency_path.c_str(), max_bytes - read_bytes,
                        "native import graph exceeds 8 MiB source read budget");
                    SourceIdentity child_identity;
                    auto child_text = read_regular_source(
                        dependency_path.c_str(), max_bytes - read_bytes,
                        "native import graph exceeds 8 MiB source read budget",
                        &child_identity, &expected_child_identity);
                    read_bytes += child_text.size();
                    // Compare descriptor identities too: hard-link aliases must
                    // not bypass self-edge rejection or duplicate unit identity.
                    for (std::size_t i = 0; i < units.size(); ++i) {
                        if (same_file(units[i]->identity, child_identity)) {
                            if (package_graph && !package_graph->same_owner(units[i]->path, dependency))
                                fail(current, "E_PACKAGE_DUPLICATE: source file identity crosses package owners");
                            selected = i;
                            break;
                        }
                    }
                    if (selected == index)
                        fail(current, "source file cannot import itself through a filesystem alias");
                    if (selected == units.size())
                        selected = visit(
                            dependency, std::move(child_text), child_identity,
                            depth + 1, false,
                            frontend::CompilerLibraryTier::Core, 0u);
                    else
                        paths.emplace(dependency.string(), selected);
                }
            }
            if (imported.local_name == current.program.module)
                fail(current, "native imported module binding conflicts with containing module");
            const auto& target = *units[selected];
            if (imported.package_selector &&
                    (!selected_namespace || target.program.namespace_name != *selected_namespace || !target.program.module_exported))
                fail(current, "E_PACKAGE_NAMESPACE: selected module's physical source does not own the exported namespace");
            if (target.program.module_exported &&
                    (imported.selected_function || imported.selected_class || imported.selected_extension))
                fail(current, "public module members require a qualified module import");
            if (!current.compiler_owned_library && !target.compiler_owned_library)
                import_edges[current.path.generic_string()].insert(target.path.generic_string());
            if (imported.selected_extension) {
                import_extension(current, imported, selected);
                continue;
            }
            if (imported.selected_function) {
                const auto found = target.functions.find(imported.selected_module);
                const auto extension = target.program.scalar_extensions.declared.find(imported.selected_module);
                if (extension != target.program.scalar_extensions.declared.end() && extension->second.exported)
                    fail(current, "E_IMPORT_KIND: '" + imported.selected_module +
                        "' is an extension method; use 'import extension " + imported.selected_module + "'");
                if (found == target.functions.end() && target.classes.count(imported.selected_module))
                    fail(current, "E_IMPORT_KIND: '" + imported.selected_module + "' is not a function");
                bool exported = false;
                if (found != target.functions.end())
                    for (const auto& arity : found->second) exported = exported || arity.second;
                if (!exported)
                    fail(current, "unknown or private imported function '" + imported.selected_module + "'");
                if (current.functions.count(imported.local_name))
                    fail(current, "imported function conflicts with local function '" + imported.local_name + "'");
                current.function_imports.emplace(imported.local_name, std::make_pair(selected, imported.selected_module));
                continue;
            }
            if (imported.selected_class) {
                const auto& name = imported.selected_module;
                const auto declared = std::find_if(target.program.classes.begin(), target.program.classes.end(),
                    [&](const ClassDecl& cls) { return cls.name == name; });
                const bool is_struct = declared != target.program.classes.end() && declared->is_struct;
                if (imported.selected_struct != is_struct && declared != target.program.classes.end())
                    fail(current, "E_IMPORT_KIND: '" + name + "' is a " + (is_struct ? "struct" : "class") +
                        "; use 'import " + (is_struct ? "type " : "class ") + name + "'");
                if (imported.selected_struct && !is_struct)
                    fail(current, (target.functions.count(name) ? "E_IMPORT_KIND: '" + name + "' is not a struct"
                        : "E_UNBOUND: imported file declares no struct '" + name + "'"));
                if (is_struct && !declared->exported)
                    fail(current, "E_PRIVATE: struct '" + name + "' is not pub");
                const auto cls = target.class_exports.find(imported.selected_module);
                if (cls == target.class_exports.end() || !cls->second)
                    fail(current, "unknown or private imported class '" + imported.selected_module + "'");
                current.class_imports.emplace(imported.local_name, std::make_pair(selected, imported.selected_module));
            } else if (imported.namespace_file) {
                // A file without a `use namespace` header takes the selected name.
                const auto reject = [&](const std::string& reason) {
                    fail(current, reason + " at byte " + std::to_string(imported.offset));
                };
                if (!target.program.module.empty())
                    reject("E_IMPORT_KIND: imported file declares module '" + target.program.module +
                           "', not a namespace; use 'import module " + target.program.module + "'");
                if (!target.program.namespace_name.empty() &&
                        target.program.namespace_name != imported.selected_module)
                    reject("E_UNBOUND: imported file declares namespace '" + target.program.namespace_name +
                           "', not '" + imported.selected_module + "'");
            } else if (target.program.module != imported.selected_module)
                fail(current, "imported file does not declare selected module '" + imported.selected_module + "'");
            if (!imported.selected_class)
                current.dependencies.emplace(imported.local_name, selected);
        }
        if (current.compiler_owned_library) {
            if (!frontend::core_closure_admitted(
                    current.core_closure,
                    current.admitted_core_provider_bits))
                fail(current,
                    "compiler-owned library closure exceeds admitted providers");
            current.core_closure_complete = true;
        }
        return index;
    }
    // A module name may itself contain dots, so its longest binding owns the member.
    static std::size_t module_dot(const Unit& unit, const std::string& name) {
        for (auto dot = name.rfind('.'); dot != std::string::npos && dot != 0; dot = name.rfind('.', dot - 1))
            if (unit.dependencies.count(name.substr(0, dot))) return dot;
        return name.find('.');
    }
    static void binding_name(const Unit& unit, const std::string& name) {
        if (unit.dependencies.count(name) || unit.class_imports.count(name) || unit.function_imports.count(name))
            fail(unit, "native module import binding cannot be shadowed: '" + name + "'");
    }
    // Set only during qualification of a method body. Preserve lexical
    // families until the receiver resolver checks scope, arity and loans.
    std::unordered_set<std::string> lexical_methods;
    void resolve_http_response_forwarder(const Unit& unit, ActorHttpResponse& response) {
        if (response.forwarder.empty()) return;
        const auto dot = response.forwarder.find('.');
        const auto binding = unit.dependencies.find(response.forwarder.substr(0, dot));
        if (binding == unit.dependencies.end()) fail(unit, "unknown HTTP response helper module");
        const auto& target = *units[binding->second];
        const auto forwarder = target.http_response_forwarders.find(response.forwarder.substr(dot + 1));
        if (forwarder == target.http_response_forwarders.end() || !forwarder->second->exported)
            fail(unit, "unknown or private native HTTP response helper '" + response.forwarder + "'");
        response.content_type = std::make_unique<Expression>();
        response.content_type->kind = Expression::Kind::String;
        response.content_type->offset = response.status->offset;
        response.content_type->name = forwarder->second->content_type;
    }
    void expression(const Unit& unit, Expression* expr,
                    const std::unordered_set<std::string>& lexical_names = {}) {
        if (!expr) return;
        expression(unit, expr->left.get(), lexical_names); expression(unit, expr->right.get(), lexical_names);
        expression(unit, expr->condition.get(), lexical_names); expression(unit, expr->condition_lhs.get(), lexical_names); expression(unit, expr->condition_rhs.get(), lexical_names);
        expression(unit, expr->when_true.get(), lexical_names); expression(unit, expr->when_false.get(), lexical_names);
        for (auto& arg : expr->arguments) expression(unit, arg.get(), lexical_names);
        if (expr->kind == Expression::Kind::ArrayConstruct) {
            if (expr->name != "int" && expr->name != "String")
                expr->name = class_type(unit, expr->name);
            return;
        }
        if (expr->kind == Expression::Kind::RecordConstruct) {
            expr->name = class_type(unit, expr->name, true);
            return;
        }
        // Preserve nominal static receivers through module linking. Local
        // value receivers continue through the ordinary typed method resolver.
        if (expr->kind == Expression::Kind::ArrayCall && expr->left &&
                expr->left->kind == Expression::Kind::Variable &&
                !lexical_names.count(expr->left->name)) {
            const auto& receiver = expr->left->name;
            if (unit.classes.count(receiver) || unit.class_imports.count(receiver)) {
                expr->left->name = class_type(unit, receiver);
            } else {
                const auto dot = receiver.find('.');
                if (dot != std::string::npos && unit.dependencies.count(receiver.substr(0, dot)))
                    expr->left->name = class_type(unit, receiver);
            }
        }
        if (expr->kind != Expression::Kind::Call || lexical_methods.count(expr->name) ||
                expr->name == array_signatures::kCodepoints || expr->name.rfind(array_signatures::kLiteral, 0) == 0) return; // made by ArraySignatures.hpp
        const auto dot = module_dot(unit, expr->name);
        const Unit* target = &unit;
        std::string member = expr->name;
        bool external = false;
        if (dot != std::string::npos) {
            const auto binding = unit.dependencies.find(expr->name.substr(0, dot));
            if (binding == unit.dependencies.end()) fail(unit, "unknown native module binding");
            target = units[binding->second].get(); member = expr->name.substr(dot + 1); external = true;
        } else if (!unit.functions.count(member)) {
            const auto imported = unit.function_imports.find(member);
            if (imported != unit.function_imports.end()) {
                target = units[imported->second.first].get(); member = imported->second.second; external = true;
            }
        }
        auto function = target->functions.find(member);
        // `Module.name(receiver, args)` also calls an extension.
        if (dot != std::string::npos && function == target->functions.end()) {
            const auto extension = target->functions.find(scalar_extensions::function_name(member));
            if (extension != target->functions.end()) { function = extension; member = extension->first; }
        }
        if (!external && member == "to_string" && expr->arguments.size() == 1 &&
                (function == target->functions.end() || !function->second.count(1))) {
            if (std::any_of(expr->argument_names.begin(), expr->argument_names.end(),
                            [](const std::string& name) { return !name.empty(); }))
                fail(unit, "native to_string requires one positional argument");
            expr->kind = Expression::Kind::ArrayCall;
            expr->left = std::move(expr->arguments.front());
            expr->arguments.clear(); expr->argument_names.clear();
            return;
        }
        if (function == target->functions.end() || !function->second.count(expr->arguments.size()))
            fail(unit, std::string(external && function == target->functions.end() ? "E_UNBOUND: " : "") +
                "unknown function or wrong call arity '" + expr->name +
                (function == target->functions.end() ? "': unknown function" : "': call arity mismatch"));
        if (external && !function->second.at(expr->arguments.size()))
            fail(unit, "E_PRIVATE: imported function is private: '" + expr->name + "'");
        expr->name = target->prefix + member;
    }
    std::string class_type(const Unit& unit, const std::string& name, bool constructing = false) {
        const auto imported = unit.class_imports.find(name);
        if (imported != unit.class_imports.end()) {
            const auto& target = *units[imported->second.first];
            if (constructing && !target.constructor_exports.at(imported->second.second))
                fail(unit, "private imported constructor is not accessible");
            return target.prefix + imported->second.second;
        }
        if (unit.classes.count(name)) return unit.prefix + name;
        const auto dot = module_dot(unit, name);
        if (dot == std::string::npos) return name;
        const auto dependency = unit.dependencies.find(name.substr(0, dot));
        if (dependency == unit.dependencies.end()) fail(unit, "unknown module in class type");
        const auto& target = *units[dependency->second];
        auto member = target.class_exports.find(name.substr(dot + 1));
        if (member == target.class_exports.end() || !member->second)
            fail(unit, "unknown or private imported class type '" + name + "'");
        if (constructing && !target.constructor_exports.at(member->first))
            fail(unit, "private imported constructor is not accessible");
        return target.prefix + member->first;
    }
    std::string sum_type(const Unit& unit, const std::string& name) {
        const auto found = std::find_if(unit.program.sum_types.begin(), unit.program.sum_types.end(),
            [&](const NativeSumType& type) { return type.name == name; });
        if (found == unit.program.sum_types.end() || found->value_class.empty()) return name;
        return native_sum_name(found->kind, found->value_type, found->error_type, found->trap_error,
            class_type(unit, found->value_class));
    }
    void local(const Unit& unit, LocalBinding& binding,
               const std::unordered_set<std::string>& lexical_names) {
        binding_name(unit, binding.name);
        if (!binding.class_name.empty()) binding.class_name = class_type(unit, binding.class_name, binding.new_class);
        if (!binding.shared_class.empty()) binding.shared_class = class_type(unit, binding.shared_class);
        if (!binding.sum_type.empty()) binding.sum_type = sum_type(unit, binding.sum_type);
        if (!binding.array_record_class.empty()) binding.array_record_class = class_type(unit, binding.array_record_class);
        expression(unit, binding.initializer.get(), lexical_names);
        for (auto& arg : binding.constructor_arguments) expression(unit, arg.get(), lexical_names);
    }
    void statement(const Unit& unit, Statement& stmt,
                   std::unordered_set<std::string>& lexical_names) {
        auto child_names = lexical_names;
        if (stmt.branch_local) {
            local(unit, *stmt.branch_local, lexical_names);
            if (stmt.kind == Statement::Kind::ScopedLocal) lexical_names.insert(stmt.branch_local->name);
            child_names.insert(stmt.branch_local->name);
        }
        expression(unit, stmt.expression.get(), lexical_names);
        const auto& condition_names = stmt.kind == Statement::Kind::ForIndex ? child_names : lexical_names;
        expression(unit, stmt.condition.get(), condition_names);
        expression(unit, stmt.condition_lhs.get(), condition_names);
        expression(unit, stmt.condition_rhs.get(), condition_names);
        expression(unit, stmt.loop_step.get(), condition_names);
        expression(unit, stmt.array_commit_length.get(), lexical_names);
        for (auto& value : stmt.array_commit_values) expression(unit, value.get(), lexical_names);
        for (auto& arm : stmt.then_statements) statement(unit, arm, child_names);
        auto else_names = lexical_names;
        for (auto& arm : stmt.else_statements) statement(unit, arm, else_names);
    }
    void qualify_function(const Unit& unit, Function& fn) {
        binding_name(unit, fn.name);
        std::unordered_set<std::string> lexical_names;
        for (const auto& parameter : fn.parameters) lexical_names.insert(parameter.name);
        if (!fn.return_class.empty()) fn.return_class = class_type(unit, fn.return_class);
        if (!fn.return_sum.empty()) fn.return_sum = sum_type(unit, fn.return_sum);
        if (!fn.method_owner.empty()) {
            for (const auto& cls : unit.program.classes)
                if (cls.name == fn.method_owner)
                    for (const auto& method : cls.methods) if (!method.static_member) lexical_methods.insert(method.name);
            fn.method_owner = class_type(unit, fn.method_owner);
        }
        for (auto& parameter : fn.parameters) {
            binding_name(unit, parameter.name);
            if (!parameter.class_name.empty()) parameter.class_name = class_type(unit, parameter.class_name);
            if (!parameter.shared_class.empty()) parameter.shared_class = class_type(unit, parameter.shared_class);
            if (!parameter.array_record_class.empty()) parameter.array_record_class = class_type(unit, parameter.array_record_class);
            if (!parameter.sum_type.empty()) parameter.sum_type = sum_type(unit, parameter.sum_type);
        }
        for (auto& binding : fn.locals) {
            local(unit, binding, lexical_names);
            lexical_names.insert(binding.name);
        }
        for (auto& stmt : fn.statements) statement(unit, stmt, lexical_names);
        auto catch_names = lexical_names;
        if (!fn.catch_binding.empty()) catch_names.insert(fn.catch_binding);
        for (auto& stmt : fn.caught_throw_defers) statement(unit, stmt, catch_names);
        for (auto& guard : fn.early_returns) {
            expression(unit, guard.condition.get(), lexical_names); expression(unit, guard.lhs.get(), lexical_names); expression(unit, guard.rhs.get(), lexical_names); expression(unit, guard.result.get(), lexical_names);
        }
        for (auto& send : fn.actor_sends) expression(unit, send.payload.get(), lexical_names);
        for (auto& write : fn.actor_field_writes) expression(unit, write.expression.get(), lexical_names);
        for (const auto& spawn : fn.actor_spawns) binding_name(unit, spawn.name);
        if (!fn.catch_binding.empty()) binding_name(unit, fn.catch_binding);
        expression(unit, fn.caught_throw_value.get(), lexical_names); expression(unit, fn.result.get(), lexical_names);
        lexical_methods.clear();
    }
};
} // namespace
Program load_native_program(const std::string& path, std::string source, SourceIdentity identity,
                            bool owned, bool scalar_loop, bool host,
                            std::uint32_t admitted_provider_bits, bool foreign_i64_granted,
                            int language_version, bool stable_local_scalar_modules) {
    return Loader(owned, scalar_loop, host, admitted_provider_bits, foreign_i64_granted,
                  language_version, stable_local_scalar_modules)
        .run(path, std::move(source), identity);
}
frontend::VerifiedNamespaceSourceSnapshotV2 admit_native_namespace_sources_v2(
    const std::filesystem::path& trusted_physical_root,
    const std::vector<std::string>& approved_members,
    std::string_view approved_manifest_sha256,
    std::string_view approved_sources_sha256,
    const frontend::NamespaceSha256& trusted_sha256) {
    // Only the future authenticated package/lock host may provide these
    // arguments. This host preparatory API does not bypass the executable
    // native module loader's fail-closed namespace import gate.
    return frontend::load_verified_namespace_source_snapshot_v2(
        trusted_physical_root, approved_members, approved_manifest_sha256,
        approved_sources_sha256, trusted_sha256);
}
} // namespace oreslang
