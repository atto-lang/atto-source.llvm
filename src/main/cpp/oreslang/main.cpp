#include "oreslang/frontend/NativeDependencyV1.hpp"
#include "oreslang/frontend/ClosedMetadataScalarV1.hpp"
#include "oreslang/backend/LlvmCodegen.hpp"
#include "oreslang/backend/OrcJitRunner.hpp"
#include "oreslang/backend/CheckedI32Source.hpp"
#include "oreslang/frontend/CoveragePlanV1.hpp"
#include "oreslang/backend/TypedOverflowRecoveryV1.hpp"
#include "oreslang/frontend/AttoIndexDeclarationsV1.hpp"
#include "oreslang/frontend/AttoToolHooksCapabilitiesV1.hpp"
#include "oreslang/frontend/ScalarIdentityWrapperV1.hpp"
#include "oreslang/backend/GradualArrayBoundsV1.hpp"
#include "oreslang/backend/CountedReadyGuest.hpp"
#include "oreslang/backend/ScalarChannelGuest.hpp"
#include "oreslang/backend/DurableCounterV1Guest.hpp"
#include "oreslang/backend/DurableScalarV1Guest.hpp"
#include "oreslang/backend/ProtocolActorCodegen.hpp"
#include "oreslang/backend/NativeSourceLogPathsV1.hpp"
#include "oreslang/backend/AttoActorInterfaceV1.hpp"
#include "oreslang/backend/AttoActorStateManifestV1.hpp"
#include "oreslang/backend/ActorRegionV1Guest.hpp"
#include "oreslang/backend/ActorRegionV2Guest.hpp"
#include "oreslang/backend/GpuG1AttoSaxpySource.hpp"
#include "oreslang/frontend/Parser.hpp"
#include "oreslang/frontend/NominalEnumV1.hpp"
#include "oreslang/frontend/NamedRecursiveScalarSource.hpp"
#include "oreslang/frontend/StaticFfiI64Aot.hpp"
#include "oreslang/types/InvertedProductionSourceMir.hpp"
#include "oreslang/types/InvertedOwnerAbiLlvmI64.hpp"
#include "oreslang/frontend/SourceInput.hpp"
#include "oreslang/frontend/ActorSourceSetAdmission.hpp"
#include "oreslang/frontend/ActorDeclaredHeaderAdmission.hpp"
#include "oreslang/frontend/CallableSelector.hpp"
#include "oreslang/frontend/ModuleLoader.hpp"
#include "oreslang/frontend/LibraryProfile.hpp"
#include "oreslang/frontend/CoreLibrarySources.hpp"
#include "oreslang/runtime/TargetAbi.hpp"
#include "oreslang/backend/EbpfXdpCodegen.hpp"
#include "oreslang/runtime/DeploymentProfile.hpp"
#include "oreslang/types/ScalarEffectIr.hpp"
#include "oreslang/runtime/CoreLog.hpp"
#include "oreslang/runtime/McpCompilerDescriptorsV1.hpp"
#include "oreslang/select_arms_v1.hpp"
#include "oreslang/types/RealtimeAnalysis.hpp"
#include "oreslang/types/NativeGuestCallGraphGate.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <new>
#include <fstream>
#include <filesystem>
#include <functional>
#include <iostream>
#include <sstream>
#include <unordered_map>
#include <map>
#include <set>
#include <utility>
#include <unordered_set>
#include <vector>
#include <utility>
#include <iterator>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <array>
#include <string_view>
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/SHA256.h"
#include "llvm/ADT/StringExtras.h"


// Compiler failures can include guest-controlled tokens and filenames.
// Never emit terminal control bytes, unbounded exception text or the exact
// source filesystem path in a native compiler diagnostic.
static void print_safe_diagnostic(std::ostream& stream, std::string_view message,
                                  std::size_t limit) {
    const auto count = std::min(message.size(), limit);
    for (std::size_t i = 0; i < count; ++i) {
        const unsigned char byte = static_cast<unsigned char>(message[i]);
        stream.put(byte >= 32 && byte < 127 ? static_cast<char>(byte) : '?');
    }
    if (message.size() > limit) stream << "...[truncated]";
}


static bool paths_alias(const char* source_path, const std::string& report_path) {
    std::error_code source_error;
    std::error_code report_error;
    const auto source = std::filesystem::weakly_canonical(
        std::filesystem::path(source_path), source_error);
    const auto report = std::filesystem::weakly_canonical(
        std::filesystem::path(report_path), report_error);
    if (source_error || report_error)
        throw std::runtime_error("cannot safely resolve rt-report/source paths");
    if (source == report) return true;
    std::error_code identity_error;
    const bool same_file = std::filesystem::equivalent(source, report, identity_error);
    if (!identity_error) return same_file;
    // libc++ may report a generic identity error when the destination does
    // not exist yet. Check that case explicitly without swallowing failures.
    std::error_code exists_error;
    const bool report_exists = std::filesystem::exists(report, exists_error);
    if (!exists_error && !report_exists) return false;
    if (identity_error == std::errc::no_such_file_or_directory) return false;
    throw std::runtime_error("cannot safely compare rt-report/source identity");
}

static std::vector<std::string> tree_shake_function_calls(
        const oreslang::Function& function,
        std::size_t remaining_budget) {
    const auto facts =
            oreslang::realtime_detail::direct_facts(function, remaining_budget);
    if (facts.call_budget_exceeded)
        throw std::runtime_error(
            "tree shaking call graph exceeds compiler edge budget");
    return facts.calls;
}

static void require_supported_tree_shake_surface(
        const oreslang::Program& program) {
    if (!program.actors.empty())
        throw std::runtime_error(
            "tree shaking currently rejects actor declarations until actor roots are modeled");
    if (!program.cooperative_loops.empty())
        throw std::runtime_error(
            "tree shaking currently rejects cooperative loop declarations until continuation ABI roots are modeled");
    if (std::any_of(
            program.functions.begin(),
            program.functions.end(),
            [](const oreslang::Function& fn) {
                return static_cast<bool>(fn.scalar_while);
            }))
        throw std::runtime_error(
            "tree shaking currently rejects scalar continuation functions until continuation ABI roots are modeled");
    if (std::any_of(
            program.functions.begin(),
            program.functions.end(),
            [](const oreslang::Function& fn) {
                return fn.async_source_i64 ||
                    !fn.source_tasks.empty() ||
                    !fn.future_pipelines.empty();
            }))
        throw std::runtime_error(
            "tree shaking currently rejects Task/Future pipeline metadata edges until they participate in the semantic reachability graph");
}

static void tree_shake_functions(oreslang::Program& program, const std::vector<std::string>& requested_roots) {
    std::unordered_map<std::string, std::size_t> definitions;
    for (std::size_t i = 0; i < program.functions.size(); ++i) {
        const auto& function = program.functions[i];
        const std::string key =
            oreslang::realtime_detail::function_key(
                function.name, function.parameters.size());
        if (!definitions.emplace(key, i).second)
            throw std::runtime_error(
                "tree shaking requires unique native function name/arity identities");
    }

    std::vector<std::string> pending;
    std::unordered_set<std::string> reachable;
    if (!requested_roots.empty()) {
        for (const auto& requested : requested_roots) {
            std::vector<std::string> matches;
            for (const auto& function : program.functions) {
                if (function.name == requested)
                    matches.push_back(oreslang::realtime_detail::function_key(
                        function.name, function.parameters.size()));
            }
            if (matches.empty())
                throw std::runtime_error("unknown tree-shake root: " + requested);
            if (matches.size() != 1)
                throw std::runtime_error("ambiguous tree-shake root: " + requested);
            if (reachable.insert(matches.front()).second) pending.push_back(matches.front());
        }
    } else {
        for (const auto& function : program.functions) {
            if (function.exported || function.name == "main") {
                const std::string key =
                    oreslang::realtime_detail::function_key(
                        function.name, function.parameters.size());
                if (reachable.insert(key).second) pending.push_back(key);
            }
            if (function.exported) {
                // LLVM names overloaded families according to family
                // cardinality. Preserve every sibling of a public overload in
                // conservative mode so removing a private sibling cannot
                // silently rename the surviving exported ABI symbol.
                for (const auto& sibling : program.functions) {
                    if (sibling.name != function.name) continue;
                    const std::string sibling_key =
                        oreslang::realtime_detail::function_key(
                            sibling.name, sibling.parameters.size());
                    if (reachable.insert(sibling_key).second)
                        pending.push_back(sibling_key);
                }
            }
        }
    }
    if (pending.empty())
        throw std::runtime_error(
            "tree shaking requires an explicit root, main, or at least one pub function");

    // Phase-0 has no class-initializer dependency edges. Never prune a
    // function that may be invoked from a constructor or a field initializer.
    // Class programs therefore admit the opt-in flag with *identity*
    // retention: all declarations and overload ABI names remain unchanged.
    // Roots were validated above and full-program target/codegen admission
    // happens before this function. Semantic class pruning must wait for the
    // independently verified Phase-2 reachability graph.
    if (!program.classes.empty()) return;

    std::size_t scanned_edges = 0;
    for (std::size_t cursor = 0; cursor < pending.size(); ++cursor) {
        const auto definition = definitions.find(pending[cursor]);
        if (definition == definitions.end())
            throw std::runtime_error("tree shaking found an unresolved function root");
        if (scanned_edges >= oreslang::realtime_detail::kMaxRealtimeCallEdges)
            throw std::runtime_error(
                "tree shaking call graph exceeds compiler edge budget");
        const auto calls = tree_shake_function_calls(
                program.functions[definition->second],
                oreslang::realtime_detail::kMaxRealtimeCallEdges - scanned_edges);
        scanned_edges += calls.size();
        for (const auto& call : calls) {
            if (!definitions.count(call))
                throw std::runtime_error(
                    "tree shaking found an unresolved direct call: " + call);
            if (reachable.insert(call).second) pending.push_back(call);
        }
    }

    program.functions.erase(
        std::remove_if(program.functions.begin(), program.functions.end(),
            [&](const oreslang::Function& function) {
                return !reachable.count(oreslang::realtime_detail::function_key(
                    function.name, function.parameters.size()));
            }),
        program.functions.end());
}




// Compiler-owned, source-admitted effect hints, v0. This intentionally reuses
// the native AST and the existing complete direct-facts walker; it never
// invokes LLVM code generation, guest execution or the hard-RT admission mode.
// Only a closed, nonrecursive, statically resolved subset can be "known".
// Unknown/partial source surfaces return INCONCLUSIVE (2), never a false PASS.
static int print_native_analysis_v0(const oreslang::Program& ast) {
    using oreslang::FunctionEffects;
    using oreslang::FunctionEffect;
    using oreslang::realtime_detail::function_key;
    struct Row {
        FunctionEffects direct{};
        std::vector<std::string> calls;
        bool unknown = false;
    };
    // The shared direct-facts walker is broader than its complete
    // exceptional-effect proof: checked arithmetic, deferred cleanup and
    // mutable locals can fail in ways its RT effect bits do not describe.
    // Only literal/variable/direct-call scalar expressions are complete in v0.
    // Use a bounded iterative walk: adversarial call-argument nesting must
    // not exhaust the host stack while a source file is being analyzed.
    const auto scalar_proven = [](const oreslang::Expression* expr) -> bool {
        if (!expr) return true;
        using ExprNode = std::pair<const oreslang::Expression*, std::size_t>;
        std::vector<ExprNode> pending{{expr, 1}};
        std::size_t visited = 0;
        while (!pending.empty()) {
            if (++visited > 4096 || pending.size() > 4096) return false;
            const auto [next, depth] = pending.back();
            pending.pop_back();
            // The subsequent real-time fact walker is recursive. Budget the
            // actual expression depth, not just the total number of nodes.
            if (depth > oreslang::realtime_detail::kMaxRealtimeCallDepth)
                return false;
            switch (next->kind) {
                case oreslang::Expression::Kind::Integer:
                case oreslang::Expression::Kind::Boolean:
                case oreslang::Expression::Kind::Variable:
                    break;
                case oreslang::Expression::Kind::Call:
                    if (next->type_arguments_present || !next->type_arguments.empty())
                        return false;
                    // Name/arity alone does not prove reordered/named binding.
                    // Wait for the shared resolved-call identity contract.
                    if (std::any_of(next->argument_names.begin(),
                            next->argument_names.end(),
                            [](const std::string& name) { return !name.empty(); }))
                        return false;
                    for (const auto& argument : next->arguments) {
                        if (!argument) return false;
                        pending.emplace_back(argument.get(), depth + 1);
                    }
                    break;
                default:
                    return false;
            }
        }
        return true;
    };
    const auto function_proven = [&](const oreslang::Function& fn) -> bool {
        if (fn.has_declared_effects || fn.scalar_while ||
            !fn.locals.empty() || !fn.early_returns.empty() ||
            !fn.actor_spawns.empty() || !fn.actor_sends.empty() ||
            !fn.actor_stops.empty() || !fn.actor_actions.empty() ||
            !fn.actor_field_writes.empty() || fn.caught_throw_value ||
            !fn.caught_throw_defers.empty() ||
            !fn.return_class.empty() || !fn.return_sum.empty() ||
            !fn.source_tasks.empty() || !fn.future_pipelines.empty() ||
            fn.async_source_i64 || !fn.ready_await_actor.empty() ||
            !fn.done_await_actor.empty() || !fn.ready_future_name.empty() ||
            !fn.ready_future_actor.empty() ||
            fn.ready_await_form != oreslang::NativeAwaitForm::None)
            return false;
        for (const auto& param : fn.parameters)
            if (!param.class_name.empty() || !param.sum_type.empty() ||
                !param.generic_type.empty() ||
                param.scalar_type == oreslang::ScalarType::String ||
                param.mode != oreslang::Parameter::Mode::Value) return false;
        for (const auto& statement : fn.statements) {
            if (statement.kind != oreslang::Statement::Kind::Return ||
                !scalar_proven( statement.expression.get()))
                return false;
        }
        return scalar_proven( fn.result.get());
    };
    // The public report escapes controls/non-ASCII and caps identities at
    // 256 bytes. An unrepresentable identity cannot receive a positive
    // certificate: otherwise two distinct names could print the same key.
    const auto reportable_id = [](std::string_view key) {
        if (key.empty() || key.size() > 256) return false;
        return std::all_of(key.begin(), key.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '/';
        });
    };
    std::map<std::string, Row> rows;
    const bool unknown_source_surface =
        !ast.module.empty() || !ast.namespace_name.empty() ||
        !ast.sum_types.empty() || !ast.type_only_declarations.empty() ||
        !ast.imports.empty() || !ast.actors.empty() || !ast.classes.empty() ||
        !ast.cooperative_loops.empty() || !ast.generators.empty() ||
        !ast.contracts.empty() || !ast.conforms.empty();
    if (ast.functions.size() > oreslang::realtime_detail::kMaxRealtimeFunctions) {
        std::cout << "ORES-ANALYZE-V0\tstatus=inconclusive\treason=function-budget\n" << std::flush;
        std::cerr << "oreslang-llvmc: analysis v0 inconclusive; function budget exceeded\n";
        return 2;
    }
    std::size_t edges = 0;
    for (const auto& fn : ast.functions) {
        const auto key = function_key(fn.name, fn.parameters.size());
        if (rows.count(key)) {
            std::cout << "ORES-ANALYZE-V0\tstatus=inconclusive\treason=ambiguous-callable\n" << std::flush;
            std::cerr << "oreslang-llvmc: analysis v0 inconclusive; ambiguous callable identity\n";
            return 2;
        }
        // Check the narrow, bounded syntax before invoking direct_facts:
        // the RT collector recursively walks nested expression children.
        // Unproven source must not exhaust the compiler's host stack merely
        // to produce an advisory result; its effect row stays inconclusive.
        const bool structural_proof = function_proven(fn);
        Row row;
        row.unknown = unknown_source_surface || !reportable_id(key) ||
            !structural_proof || fn.native_internal ||
            (fn.has_declared_effects && !fn.declared_effects.valid());
        if (structural_proof) {
            const auto remaining =
                oreslang::realtime_detail::kMaxRealtimeCallEdges - edges;
            const auto facts =
                oreslang::realtime_detail::direct_facts(fn, remaining, &ast);
            if (facts.call_budget_exceeded) {
                std::cout << "ORES-ANALYZE-V0\tstatus=inconclusive\treason=call-graph-budget\n" << std::flush;
                std::cerr << "oreslang-llvmc: analysis v0 inconclusive; call graph budget exceeded\n";
                return 2;
            }
            edges += facts.calls.size();
            row.direct = facts.effects;
            row.calls = facts.calls;
            row.unknown = row.unknown || !facts.effects.valid() ||
                !facts.bounded_calls || !facts.bounded_cleanup ||
                facts.unsupported_runtime;
        }
        rows.emplace(key, std::move(row));
    }
    struct Result { FunctionEffects effects{}; bool unknown = false; };
    std::map<std::string, Result> resolved;
    std::set<std::string> active;
    std::function<Result(const std::string&)> visit =
        [&](const std::string& key) -> Result {
            if (const auto found = resolved.find(key); found != resolved.end())
                return found->second;
            // Refuse an unbounded DFS on attacker-controlled native call graphs.
            // A deep acyclic call chain is still unknown, not a proven effect-free graph.
            if (active.size() >= oreslang::realtime_detail::kMaxRealtimeCallDepth)
                return {{}, true};
            if (!active.insert(key).second)
                return {{}, true}; // cycle: never infer pure from recursion
            const auto row = rows.find(key);
            if (row == rows.end()) {
                active.erase(key);
                return {{}, true}; // unresolved/external call
            }
            Result result{row->second.direct, row->second.unknown};
            for (const auto& callee : row->second.calls) {
                const auto child = visit(callee);
                result.effects = result.effects.united(child.effects);
                result.unknown |= child.unknown;
            }
            active.erase(key);
            if (!result.effects.valid()) result.unknown = true;
            resolved.emplace(key, result);
            return result;
        };
    const std::pair<std::string_view, FunctionEffect> effect_names[] = {
        {"state.read", FunctionEffect::StateRead},
        {"state.write", FunctionEffect::StateWrite},
        {"suspend", FunctionEffect::Suspend},
        {"io", FunctionEffect::Io},
        {"alloc", FunctionEffect::Alloc},
        {"block", FunctionEffect::Block},
        {"ffi", FunctionEffect::Ffi},
        {"throw", FunctionEffect::Throw},
        {"raise", FunctionEffect::Raise},
        {"panic", FunctionEffect::Panic}
    };
    bool any_unknown = false;
    for (const auto& [key, row] : rows) {
        (void)row;
        const auto result = visit(key);
        any_unknown |= result.unknown;
        std::cout << "ORES-ANALYZE-V0\t";
        print_safe_diagnostic(std::cout, key, 256);
        std::cout << "\tstatus=" << (result.unknown ? "inconclusive" : "known")
                  << "\tknown_effects=";
        bool first = true;
        for (const auto& entry : effect_names) {
            if (!result.effects.has(entry.second)) continue;
            if (!first) std::cout << ',';
            std::cout << entry.first;
            first = false;
        }
        if (first) std::cout << "none";
        std::cout << '\n';
    }
    if (rows.empty()) {
        std::cout << "ORES-ANALYZE-V0\tstatus=inconclusive\treason=no-callables\n";
        any_unknown = true;
    }
    if (any_unknown)
        std::cerr << "oreslang-llvmc: analysis v0 inconclusive; unsupported or unresolved effect closure\n";
    std::cout.flush();
    return any_unknown ? 2 : 0;
}

// This deliberately narrow strict AOT admission path proves *static scalar
// call graph closure* before LLVM IR emission. It is not proof of actor heaps,
// complete guest AOT, whole-program no-GC, WCET, or linker/FFI reachability.
// Reuse the same compiler-maintained expression/statement scanner as the
// hard-RT analysis; never trust source-text keyword scans as a graph oracle.
static void require_sealed_scalar_aot_graph(const oreslang::Program& program,
                                             bool allow_class_fields = false) {
    using namespace oreslang;
    namespace detail = oreslang::realtime_detail;
    if (program.native_continuation || !program.actors.empty() ||
        (!allow_class_fields && !program.classes.empty()) ||
        !program.generators.empty() || !program.cooperative_loops.empty() ||
        !program.imports.empty() || !program.contracts.empty() ||
        !program.type_only_declarations.empty() || !program.sum_types.empty() ||
        !program.conforms.empty() || !program.type_constraint_descriptors.empty())
        throw std::runtime_error(
            "sealed scalar AOT rejects non-scalar declarations until their "
            "dispatch, initialization, continuation and drop roots are verified");

    // Only immutable literal scalar class fields are admitted in this
    // subprofile; no method dispatch, owned arrays, mutable state, nested
    // aggregates or unmodeled constructor side effects.
    std::unordered_set<std::string> admitted_classes;
    if (allow_class_fields) {
        if (program.classes.size() > 32)
            throw std::runtime_error("sealed class-field AOT class limit exceeded");
        for (const auto& cls : program.classes) {
            if (!admitted_classes.insert(cls.name).second)
                throw std::runtime_error("sealed class-field AOT duplicate nominal class");
            if (!cls.methods.empty() || cls.explicit_constructor ||
                !cls.constructor_parameters.empty() ||
                !cls.constructor_parameter_types.empty())
                throw std::runtime_error(
                    "sealed class-field AOT rejects methods or parameterized constructors");
            if (cls.fields.empty() || cls.fields.size() > 16)
                throw std::runtime_error("sealed class-field AOT requires 1-16 static fields");
            for (const auto& field : cls.fields) {
                const auto* initial = field.initializer_expression.get();
                if (!field.final_field || field.mutable_referent || field.int_array ||
                    !field.class_name.empty() || !field.sum_type.empty() ||
                    field.constructor_argument || field.scalar_type == ScalarType::String ||
                    !initial ||
                    (initial->kind != Expression::Kind::Integer &&
                     initial->kind != Expression::Kind::Boolean) ||
                    // A literal is a leaf in the checked AST. The kind alone
                    // is not an authorization to ignore future child edges.
                    initial->left || initial->right || initial->condition ||
                    initial->condition_lhs || initial->condition_rhs ||
                    initial->when_true || initial->when_false ||
                    !initial->arguments.empty() ||
                    !initial->argument_names.empty() ||
                    initial->type_arguments_present ||
                    !initial->type_arguments.empty())
                    throw std::runtime_error(
                        "sealed class fields require immutable literal scalar defaults");
            }
        }
    }

    if (program.functions.empty() ||
        program.functions.size() > detail::kMaxRealtimeFunctions)
        throw std::runtime_error("sealed scalar AOT requires a bounded function graph");

    std::unordered_set<std::string> definitions;
    for (const auto& function : program.functions) {
        const auto key = detail::function_key(
            function.name, function.parameters.size());
        if (!definitions.insert(key).second)
            throw std::runtime_error("sealed scalar AOT rejects duplicate function identity");
    }
    if (!definitions.count("main/0"))
        throw std::runtime_error("sealed scalar AOT requires a statically known main/0 entry");

    std::size_t remaining_edges = detail::kMaxRealtimeCallEdges;
    for (const auto& function : program.functions) {
        if (!function.generic_parameters.empty() ||
            !function.method_owner.empty() || function.native_internal ||
            !function.c_export_u32_symbol.empty() ||
            function.scalar_while || function.async_source_i64 ||
            !function.source_tasks.empty() || !function.future_pipelines.empty() ||
            !function.actor_spawns.empty() || !function.actor_sends.empty() ||
            !function.actor_stops.empty() || !function.actor_actions.empty() ||
            !function.actor_field_writes.empty() ||
            !function.ready_await_actor.empty() || !function.done_await_actor.empty() ||
            function.ready_await_form != NativeAwaitForm::None ||
            !function.ready_future_name.empty() ||
            !function.ready_future_actor.empty() ||
            !function.return_class.empty() || !function.return_sum.empty() ||
            function.caught_throw_value ||
            function.return_type == ScalarType::String)
            throw std::runtime_error(
                "sealed scalar AOT rejects unmodeled function, ownership or suspension roots");
        for (const auto& param : function.parameters)
            if (!param.class_name.empty() || !param.sum_type.empty() ||
                param.mode != Parameter::Mode::Value ||
                param.scalar_type == ScalarType::String ||
                !param.generic_type.empty())
                throw std::runtime_error(
                    "sealed scalar AOT rejects non-scalar or borrowed parameter ABI");

        // Every class instance is born as a fresh local stack owner. The
        // shared type/ownership validator has already verified public reads.
        // Reject any captured, borrowed, moved or returned class instance.
        for (const auto& local : function.locals) {
            if (!local.class_name.empty()) {
                if (!allow_class_fields || !admitted_classes.count(local.class_name) ||
                    !local.new_class || local.record_view || local.move_class ||
                    !local.move_source.empty() || local.initializer ||
                    !local.constructor_arguments.empty() || local.heap_owned ||
                    local.int_array || !local.sum_type.empty() ||
                    local.owner_mutable || local.field_mutable)
                    throw std::runtime_error(
                        "sealed class-field AOT requires a fresh stack-only class local");
            } else if (local.new_class || local.record_view || local.move_class ||
                       !local.move_source.empty()) {
                throw std::runtime_error(
                    "sealed class-field AOT rejects unmodeled local ownership");
            }
        }

        // Independently pin each class-field read to a known stack-local
        // owner and public literal class layout. Effect bits alone do not
        // establish field identity: a future expression kind must not get
        // implicit AOT admission merely by reporting StateRead.
        std::unordered_map<std::string, const ClassDecl*> owned_locals;
        std::unordered_set<std::string> local_names;
        for (const auto& local : function.locals) {
            if (!local_names.insert(local.name).second)
                throw std::runtime_error(
                    "sealed AOT rejects duplicate local binding identities");
            if (local.class_name.empty()) continue;
            const auto cls = std::find_if(
                program.classes.begin(), program.classes.end(),
                [&](const ClassDecl& candidate) {
                    return candidate.name == local.class_name;
                });
            if (cls == program.classes.end())
                throw std::runtime_error(
                    "sealed class-field AOT rejects unknown local class layout");
            if (!owned_locals.emplace(local.name, &*cls).second)
                throw std::runtime_error(
                    "sealed class-field AOT rejects duplicate local class ownership");
        }
        const auto verify_expression = [&](const auto& self,
                                          const Expression* expr) -> void {
            if (!expr) return;
            if (expr->kind == Expression::Kind::Field) {
                if (!allow_class_fields || !expr->left ||
                    expr->left->kind != Expression::Kind::Variable)
                    throw std::runtime_error(
                        "sealed class-field AOT rejects unverified field receiver");
                const auto owner = owned_locals.find(expr->left->name);
                if (owner == owned_locals.end())
                    throw std::runtime_error(
                        "sealed class-field AOT rejects nonlocal field receiver");
                const auto& fields = owner->second->fields;
                const auto field = std::find_if(
                    fields.begin(), fields.end(),
                    [&](const ClassField& candidate) {
                        return candidate.name == expr->name;
                    });
                if (field == fields.end() || !field->public_member)
                    throw std::runtime_error(
                        "sealed class-field AOT rejects unregistered or private field");
            }
            self(self, expr->left.get());
            self(self, expr->right.get());
            self(self, expr->condition.get());
            self(self, expr->condition_lhs.get());
            self(self, expr->condition_rhs.get());
            self(self, expr->when_true.get());
            self(self, expr->when_false.get());
            for (const auto& argument : expr->arguments)
                self(self, argument.get());
        };
        const auto verify_statement = [&](const auto& self,
                                         const Statement& statement) -> void {
            // This list is explicit: a new AST statement kind must never
            // inherit admission by relying on a stale effect scanner.
            switch (statement.kind) {
                case Statement::Kind::Call:
                case Statement::Kind::Conditional:
                case Statement::Kind::ScopedLocal:
                case Statement::Kind::Return:
                    break;
                case Statement::Kind::FieldWrite:
                case Statement::Kind::ScalarWrite:
                case Statement::Kind::Defer:
                case Statement::Kind::ArrayCommitFilled:
                case Statement::Kind::ForEach:
                case Statement::Kind::ForIndex:
                default:
                    throw std::runtime_error(
                        "sealed AOT rejects unmodeled or mutating statement kinds");
            }
            if (statement.branch_local) {
                if (owned_locals.count(statement.branch_local->name))
                    throw std::runtime_error(
                        "sealed class-field AOT rejects shadowed class owner");
                if (!statement.branch_local->class_name.empty() ||
                    statement.branch_local->new_class ||
                    statement.branch_local->record_view ||
                    statement.branch_local->move_class ||
                    !statement.branch_local->move_source.empty() ||
                    statement.branch_local->heap_owned ||
                    statement.branch_local->int_array ||
                    !statement.branch_local->sum_type.empty() ||
                    !statement.branch_local->constructor_arguments.empty())
                    throw std::runtime_error(
                        "sealed class-field AOT rejects unverified scoped class owners");
                verify_expression(verify_expression,
                                  statement.branch_local->initializer.get());
                for (const auto& argument :
                     statement.branch_local->constructor_arguments)
                    verify_expression(verify_expression, argument.get());
            }
            verify_expression(verify_expression, statement.expression.get());
            verify_expression(verify_expression, statement.condition.get());
            verify_expression(verify_expression, statement.condition_lhs.get());
            verify_expression(verify_expression, statement.condition_rhs.get());
            verify_expression(verify_expression, statement.loop_step.get());
            verify_expression(verify_expression,
                              statement.array_commit_length.get());
            for (const auto& value : statement.array_commit_values)
                verify_expression(verify_expression, value.get());
            for (const auto& child : statement.then_statements)
                self(self, child);
            for (const auto& child : statement.else_statements)
                self(self, child);
        };
        for (const auto& local : function.locals) {
            verify_expression(verify_expression, local.initializer.get());
            for (const auto& argument : local.constructor_arguments)
                verify_expression(verify_expression, argument.get());
        }
        for (const auto& statement : function.statements)
            verify_statement(verify_statement, statement);
        for (const auto& guard : function.early_returns) {
            verify_expression(verify_expression, guard.condition.get());
            verify_expression(verify_expression, guard.lhs.get());
            verify_expression(verify_expression, guard.rhs.get());
            verify_expression(verify_expression, guard.result.get());
        }
        verify_expression(verify_expression, function.result.get());

        const auto facts = detail::direct_facts(function, remaining_edges, &program);
        // Only typechecked scalar field reads add an admissible effect.
        // Allocation, mutation, unknown bits, IO, suspension and FFI reject.
        const std::uint32_t permitted_effect_bits = allow_class_fields
            ? static_cast<std::uint32_t>(FunctionEffect::StateRead) : 0u;
        if (facts.call_budget_exceeded || !facts.bounded_calls ||
            !facts.bounded_cleanup || facts.unsupported_runtime ||
            facts.unqualified_copy_or_share || facts.unmodeled_expression ||
            !facts.effects.valid() ||
            (facts.effects.bits & ~permitted_effect_bits) != 0u)
            throw std::runtime_error(
                "sealed AOT requires fully modeled statically admitted effects and calls");
        if (facts.calls.size() > remaining_edges)
            throw std::runtime_error("sealed scalar AOT call graph edge budget exceeded");
        remaining_edges -= facts.calls.size();
        for (const auto& callee : facts.calls)
            if (!definitions.count(callee))
                throw std::runtime_error(
                    "sealed scalar AOT rejects unresolved callable: " + callee);
    }
}

static void require_actor_region_v1_aot_graph(const oreslang::Program& program) {
    using namespace oreslang;
    // Reuse the existing fully resolved sealed class-field checker. The new
    // profile narrows it further: class owners may exist only in main/0 and
    // may not cross a function boundary.
    require_sealed_scalar_aot_graph(program, true);
    const auto main = std::find_if(program.functions.begin(), program.functions.end(),
        [](const Function& fn) { return fn.name == "main" && fn.parameters.empty(); });
    if (main == program.functions.end() || main->returns_void ||
        main->return_type != ScalarType::I64)
        throw std::runtime_error("actor-region-v1 requires a synchronous int main/0");
    std::size_t owners = 0;
    for (const auto& fn : program.functions) {
        if (!fn.return_class.empty() ||
            std::any_of(fn.parameters.begin(), fn.parameters.end(),
                [](const Parameter& parameter) { return !parameter.class_name.empty(); }))
            throw std::runtime_error(
                "actor-region-v1 forbids class-valued parameters and returns until owner transfer lowering exists");
        for (const auto& local : fn.locals) {
            if (local.class_name.empty()) continue;
            if (&fn != &*main)
                throw std::runtime_error(
                    "actor-region-v1 class owners are restricted to main/0 in v1");
            if (!local.new_class || local.record_view || local.move_class ||
                !local.move_source.empty() || local.heap_owned || local.int_array ||
                !local.constructor_arguments.empty() || local.owner_mutable ||
                local.field_mutable)
                throw std::runtime_error(
                    "actor-region-v1 requires fresh immutable class owners");
            ++owners;
        }
        // Branch-local owners need path-sensitive destruction and are outside
        // this v1 root-frame profile. Reject them before codegen instead of
        // allowing a class inside ScopedLocal/ForIndex to bypass slot counting.
        std::function<void(const Statement&)> reject_scoped_class_owners =
            [&](const Statement& statement) {
                if (statement.branch_local &&
                    !statement.branch_local->class_name.empty())
                    throw std::runtime_error(
                        "actor-region-v1 rejects branch-scoped class owners until path-sensitive cleanup is proven");
                for (const auto& child : statement.then_statements)
                    reject_scoped_class_owners(child);
                for (const auto& child : statement.else_statements)
                    reject_scoped_class_owners(child);
            };
        for (const auto& statement : fn.statements)
            reject_scoped_class_owners(statement);
    }
    if (!owners || owners > 4096)
        throw std::runtime_error(
            "actor-region-v1 requires between 1 and 4096 lexical class owners");
    for (const auto& cls : program.classes) {
        const std::size_t bytes = cls.fields.size() * sizeof(std::int64_t);
        if (!bytes || bytes > 1024u * 1024u)
            throw std::runtime_error("actor-region-v1 class layout exceeds region slot bounds");
        for (const auto& field : cls.fields)
            if (!field.final_field || field.mutable_referent || field.int_array ||
                !field.class_name.empty() || !field.sum_type.empty() ||
                field.scalar_type == ScalarType::String)
                throw std::runtime_error(
                    "actor-region-v1 supports only immutable scalar class fields");
    }
}

static int compile_command(int argc, char** argv) {
    if (argc > 1 && (std::string_view(argv[1]) == "--native-dep-v1" ||
                     std::string_view(argv[1]) == "--native-session-v1"))
        return oreslang::native_dep_v1::run(argc, argv);
    // Explicit local cross-compilation to one target. No execution or linking.
    if (argc>1 && std::string_view(argv[1])=="--experimental-byval-ir-v1") {
        try {
            if (argc!=4 || std::string_view(argv[2])!="x86_64-unknown-linux-gnu" ||
                std::filesystem::path(argv[3]).extension()!=".atto")
                throw std::invalid_argument("usage: --experimental-byval-ir-v1 x86_64-unknown-linux-gnu source.atto");
            constexpr std::size_t limit=16384;
            const auto id=capture_source_identity(argv[3],limit,"byval input too large");
            const auto source=read_regular_source(argv[3],limit,"byval input too large",nullptr,&id);
            require_valid_source_utf8(source);
            const auto ir=oreslang::emit_direct_pair_module(source);
            std::cout<<ir;
            std::cout.flush();
            return std::cout?0:1;
        } catch (const std::exception& e) {
            print_safe_diagnostic(std::cerr,e.what(),512);
            std::cerr<<'\n';
            return 2;
        }
    }

    // Local build tool only. The caller supplies trusted pins, never a guest.
    if (argc>1 && std::string_view(argv[1])=="--experimental-scalar-link-v1") {
        using namespace oreslang::package_interface;
        const std::string mode=argc>2?argv[2]:"";
        if (!((argc==8 && (mode=="header" || mode=="provider")) ||
              (argc==10 && mode=="consumer"))) {
            std::cerr<<"usage: --experimental-scalar-link-v1 header|provider|consumer DOMAIN RELEASE MODULE SOURCE_SHA256 SOURCE [INTERFACE_SHA256 INTERFACE]\n";
            return 2;
        }
        try {
            const std::string domain=argv[3], release=argv[4], module=argv[5];
            if (!detail::package_instance(domain) || !detail::package_instance(release) ||
                !detail::alias(module))
                throw std::runtime_error("invalid scalar link identity");
            auto read=[](const char* path,std::size_t limit) {
                const auto id=capture_source_identity(path,limit,"scalar link input too large");
                return read_regular_source(path,limit,"scalar link input too large",nullptr,&id);
            };
            const auto source=read(argv[7],65536);
            require_valid_source_utf8(source);
            using Bytes=std::vector<std::uint8_t>;
            if (sha256(Bytes(source.begin(),source.end()))!=argv[6])
                throw std::runtime_error("scalar link source digest mismatch");
            if (source.find("// ores:")!=std::string::npos)
                throw std::runtime_error("target directives unsupported");

            DependencyPin pin{module,release,"atto-llvm-1","llvm-aot-v1","ownership-strict-v1",{}};
            Bytes bytes;
            std::string fn;
            if (mode=="consumer") {
                const auto file=read(argv[9],4096);
                bytes.assign(file.begin(),file.end());
                pin.namespaces.push_back({module,argv[8]});
            } else {
                const auto program=oreslang::parse_unresolved_program(source);
                if (program.functions.size()!=1)
                    throw std::runtime_error("expected one scalar function");
                fn=program.functions.front().name;
                // Project ORESI v1, then validate the complete provider before publishing.
                bytes={'O','R','E','S','I',0,1};
                auto field=[&](std::string_view value) {
                    const auto n=static_cast<std::uint32_t>(value.size());
                    for(int i=3;i>=0;--i) bytes.push_back(static_cast<std::uint8_t>(n>>(8*i)));
                    bytes.insert(bytes.end(),value.begin(),value.end());
                };
                field(module); field(pin.compiler_version); field(pin.target_abi); field(pin.feature_policy);
                bytes.insert(bytes.end(),{0,0,0,2});
                field(module); bytes.push_back(0); field(module); field("");
                field(module); bytes.push_back(1); field(fn); field("():int");
                pin.namespaces.push_back({module,sha256(bytes)});
            }
            const auto proof=admit(pin,{{module,bytes}});
            const auto& entries=proof.namespace_exports(module);
            if (entries.size()!=2 || entries[0].kind!=0 || entries[0].module!=module ||
                entries[0].name!=module || !entries[0].signature.empty() ||
                entries[1].kind!=1 || entries[1].module!=module || entries[1].signature!="():int" ||
                !detail::alias(entries[1].name) || entries[1].name=="main")
                throw std::runtime_error("unexpected scalar interface");
            const ScalarLogicalSlotPin slot{domain,module,release,pin.compiler_version,pin.feature_policy};
            const oreslang::VerifiedScalarNamespaceBinding binding{proof,slot,module};
            const auto ir=mode=="consumer"
                ? oreslang::emit_verified_scalar_namespace_consumer(source,{binding})
                : oreslang::emit_verified_scalar_namespace_provider(source,argv[6],binding,module,fn);
            std::cout.exceptions(std::ios::badbit|std::ios::failbit);
            if (mode=="header")
                std::cout.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
            else std::cout<<ir;
            std::cout.flush();
            return 0;
        } catch (const std::exception& e) {
            print_safe_diagnostic(std::cerr,e.what(),512);
            std::cerr<<'\n';
            return 1;
        }
    }
    if (argc > 1 && std::string_view(argv[1])=="--experimental-scalar-wrapper-elision-v1") {
        if(argc!=3 || argv[2][0]=='-') { std::cerr<<"usage: --experimental-scalar-wrapper-elision-v1 SOURCE\n"; return 2; }
        try {
            constexpr std::size_t limit=65536;
            const auto expected=capture_source_identity(argv[2],limit,"wrapper source exceeds limit");
            const auto source=read_regular_source(argv[2],limit,"wrapper source exceeds limit",nullptr,&expected);
            require_valid_source_utf8(source);
            if(source.find("// ores:")!=std::string::npos) throw std::runtime_error("target directives unsupported");
            auto program=oreslang::parse_program(source);
            (void)oreslang::emit_verified_llvm_ir(program);
            const auto count=oreslang::scalar_identity_wrapper_v1::elide(program,source);
            const auto ir=oreslang::emit_verified_llvm_ir(program);
            std::cout.exceptions(std::ios::badbit|std::ios::failbit);
            std::cout<<ir; std::cout.flush();
            std::cerr<<"SCALAR_WRAPPER_ELISION_V1 count="<<count<<"\n";
            return 0;
        } catch(const std::exception&) {
            std::cerr<<"E_WRAPPER_PROFILE\n"; return 1;
        }
    }
    if(argc>1 && std::string_view(argv[1])=="--experimental-metadata-scalar-v1"){
        if(argc!=3 || argv[2][0]=='-'){std::cerr<<"E_METADATA_CLOSED\n";return 2;}
        try{
            const auto expected=capture_source_identity(argv[2],4096,"metadata source exceeds limit");
            const auto source=read_regular_source(argv[2],4096,"metadata source exceeds limit",nullptr,&expected);
            require_valid_source_utf8(source);
            const auto ordinary=atto::metadata_scalar_v1::lower(source,false);
            const auto program=oreslang::parse_program(ordinary);
            const auto ir=oreslang::emit_verified_llvm_ir(program);
            std::cout.exceptions(std::ios::badbit|std::ios::failbit);
            std::cout<<ir;std::cout.flush();return 0;
        }catch(const std::exception&){std::cerr<<"E_METADATA_CLOSED\n";return 1;}
    }

    // Explicit isolated profile. No target flags, imports, effect receipts or
    // ordinary source grammar changes. Publish IR only after full verification.
    if (argc > 1 && (std::string_view(argv[1]) == "--experimental-checked-i32-v1" ||
                     std::string_view(argv[1]) == "--experimental-static-checked-i32-v1" ||
                     std::string_view(argv[1]) == "--experimental-static-checked-i32-scale-v1")) {
        if (argc != 3 || argv[2][0] == '-') {
            std::cerr << "usage: oreslang-llvmc --experimental-checked-i32-v1 SOURCE\n";
            return 2;
        }
        try {
            constexpr std::size_t limit = 65536;
            const auto expected = capture_source_identity(argv[2], limit, "i32 source too large");
            const auto source = read_regular_source(argv[2], limit, "i32 source too large", nullptr, &expected);
            require_valid_source_utf8(source);
            const bool strength_reduce = std::string_view(argv[1]) == "--experimental-static-checked-i32-scale-v1";
            const auto ir = oreslang::checked_i32_source::compile(source,
                strength_reduce || std::string_view(argv[1]) == "--experimental-static-checked-i32-v1",
                strength_reduce);
            std::cout.exceptions(std::ios::badbit | std::ios::failbit);
            std::cout << ir; std::cout.flush(); return 0;
        } catch (const std::exception& error) {
            if (std::string_view(error.what()) == "E_CHECKED_I32_UNPROVEN")
                std::cerr << "E_CHECKED_I32_UNPROVEN: arithmetic not proven safe\n";
            else std::cerr << "E_CHECKED_I32_SOURCE: rejected source or unsupported profile\n";
            return 1;
        }
    }
    if (argc > 1 && std::string_view(argv[1]) == "--verify-bounds-v1") {
        if (argc != 5 || argv[3][0] == '-' ||
                (std::string_view(argv[2]) != "report" && std::string_view(argv[2]) != "require")) {
            std::cerr << "usage: oreslang-llvmc --verify-bounds-v1 report|require SOURCE CALLABLE\n";
            return 2;
        }
        try {
            constexpr std::size_t limit = 64u * 1024u;
            const auto expected = capture_source_identity(argv[3], limit, "bounds source too large");
            const auto source = read_regular_source(argv[3], limit, "bounds source too large", nullptr, &expected);
            require_valid_source_utf8(source);
            if (source.find("// ores:") != std::string::npos)
                throw std::runtime_error("E_VERIFY_BOUNDS_UNSUPPORTED: target directives require separate admission");
            const auto program = oreslang::parse_program(source);
            const auto ir = oreslang::emit_verified_llvm_ir(program);
            const bool require = std::string_view(argv[2]) == "require";
            const auto report = oreslang::gradual_array_bounds_v1::verify(program, source, argv[4], require);
            std::cout.exceptions(std::ios::badbit | std::ios::failbit);
            if (require) std::cout << ir;
            else std::cout << report << '\n';
            std::cout.flush();
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "oreslang-llvmc: " << error.what() << '\n';
            return 1;
        }
    }
    // Host-side tool-hook capability manifest; compiles nothing.
    if (argc > 1 && std::string_view(argv[1]) == "--instrument-capabilities") {
        if (argc != 2) {
            std::cerr << "usage: oreslang-llvmc --instrument-capabilities\n";
            return 2;
        }
        std::cout << oreslang::tool_hooks_v1::capabilities();
        std::cout.flush();
        return std::cout ? 0 : 1;
    }
    // Dedicated opt-in host-side projection. No ordinary compilation path,
    // output artifact, CLI capability, or runtime is changed by this mode.
    if (argc > 1 && (std::string_view(argv[1]) == "--index-facts-v1" || std::string_view(argv[1]) == "--index-cfg-v1")) {
        if (argc != 4 || argv[2][0] == '-' ||
                !oreslang::index_facts_v1::logical_unit(argv[3])) {
            std::cerr << "usage: oreslang-llvmc --index-facts-v1 SOURCE LOGICAL.atto\n";
            return 2;
        }
        try {
            constexpr std::size_t limit = 8u * 1024u * 1024u;
            const auto expected = capture_source_identity(argv[2], limit, "index source too large");
            const auto source = read_regular_source(argv[2], limit, "index source too large",
                                                    nullptr, &expected);
            require_valid_source_utf8(source);
            if (source.find("// ores:") != std::string::npos)
                throw std::runtime_error("index pilot rejects target capability directives");
            const auto program = oreslang::parse_program(source);
            // Construct privately; unsupported declarations cannot publish
            // even a header. Verify the ordinary native IR before release.
            const bool cfg = std::string_view(argv[1]) == "--index-cfg-v1";
            const auto facts = cfg ? oreslang::emit_verified_scalar_cfg_v1(program,source,argv[3]) : oreslang::index_facts_v1::declarations(program, source, argv[3]);
            if (!cfg) (void)oreslang::emit_verified_llvm_ir(program);
            std::cout.exceptions(std::ios::badbit | std::ios::failbit);
            std::cout << facts; if (cfg) std::cout << "\n";
            std::cout.flush();
            return 0;
        } catch (const std::exception&) {
            std::cerr << "LLVM index pilot: source rejected or unsupported profile\n";
            return 1;
        }
    }
    // Ordinary host IR with coverage counters, plus the map that names them.
    if (argc > 1 && std::string_view(argv[1]) == "--coverage-ir-v1") {
        if (argc != 5 || argv[2][0] == '-' || argv[4][0] == '-' ||
                !oreslang::index_facts_v1::logical_unit(argv[3])) {
            std::cerr << "usage: oreslang-llvmc --coverage-ir-v1 SOURCE LOGICAL.atto MAP.json\n";
            return 2;
        }
        try {
            constexpr std::size_t limit = 8u * 1024u * 1024u;
            const auto expected = capture_source_identity(argv[2], limit, "coverage source too large");
            const auto source = read_regular_source(argv[2], limit, "coverage source too large",
                                                    nullptr, &expected);
            require_valid_source_utf8(source);
            if (source.find("// ores:") != std::string::npos)
                oreslang::coverage_v1::unsupported("target capability directives");
            std::ifstream self(llvm::sys::fs::getMainExecutable(
                argv[0], reinterpret_cast<void*>(&print_safe_diagnostic)), std::ios::binary);
            const std::vector<std::uint8_t> compiler{std::istreambuf_iterator<char>(self), {}};
            if (compiler.empty())
                throw std::runtime_error("cannot bind coverage to the compiler executable");
            const auto out = oreslang::emit_coverage_ir_v1(
                source, argv[3], llvm::toHex(llvm::SHA256::hash(compiler), /*LowerCase=*/true));
            // Never overwrite a map: runs already recorded may name it.
            std::unique_ptr<std::FILE, int (*)(std::FILE*)> map(std::fopen(argv[4], "wx"), std::fclose);
            if (!map || std::fwrite(out.map.data(), 1, out.map.size(), map.get()) != out.map.size() ||
                    std::fflush(map.get()) != 0)
                throw std::runtime_error("cannot create the coverage map (it must not exist)");
            std::cout << out.ir;
            std::cout.flush();
            return std::cout ? 0 : 1;
        } catch (const std::exception& error) {
            std::cerr << "oreslang-llvmc: ";
            print_safe_diagnostic(std::cerr, error.what(), 512);
            std::cerr << '\n';
            return 1;
        }
    }
#ifdef ATTO_TEST_INTERFACE_CONSUMER
    // File round-trip of the closed scalar fixture. Pins are fixed independently
    // of supplied bytes. This is not a production interface import command.
    if (argc==5 && std::string_view(argv[1])=="--selftest-interface-consumer-files") {
        try {
            using namespace oreslang::package_interface;
            const std::string release=argv[2];
            if (release!="1" && release!="2")
                throw std::runtime_error("invalid fixture release");
            auto load=[](const char* path,const std::string& name,
                         const std::string& release_id,const std::string& digest) {
                const auto identity=capture_source_identity(path,4096,"fixture interface too large");
                const auto data=read_regular_source(path,4096,"fixture interface too large",nullptr,&identity);
                const std::vector<std::uint8_t> bytes(data.begin(),data.end());
                DependencyPin pin{name,"fixture/"+name+"@"+release_id,
                    "atto-llvm-1","llvm-aot-v1","ownership-strict-v1",{{name,digest}}};
                return admit(pin,{{name,bytes}});
            };
            const auto cart=load(argv[3],"cart",release,
                "953146f806df330f53c6c2eea071f69065ffe667c2bdb85198d86803396a061e");
            const auto tax=load(argv[4],"tax","1",
                "de69d621238e49e0fd4b4b76b68afda2c9172afc7136577ff3758bcef9f08c7c");
            const ScalarLogicalSlotPin cart_slot{"fixture/app","cart",
                "fixture/cart@"+release,"atto-llvm-1","ownership-strict-v1"};
            const ScalarLogicalSlotPin tax_slot{"fixture/app","tax","fixture/tax@1",
                "atto-llvm-1","ownership-strict-v1"};
            const std::string source="import namespace cart from \"cart\"; import namespace tax from \"tax\"; pub fnc main(): int { return cart.value() + tax.value(); }";
            const auto ir=oreslang::emit_verified_scalar_namespace_consumer(source,
                {{cart,cart_slot,"cart"},{tax,tax_slot,"tax"}});
            std::cout<<ir;
            std::cout.flush();
            return std::cout?0:1;
        } catch(const std::exception& e) {
            print_safe_diagnostic(std::cerr,e.what(),512);
            std::cerr<<'\n';
            return 65;
        }
    }

    // Test-only fixed metadata and checked scalar interface projection.
    // Production builds have no such CLI modes.
    if ((argc==3 && std::string_view(argv[1])=="--selftest-interface-consumer") ||
        (argc==4 && (std::string_view(argv[1])=="--selftest-interface-provider" ||
                     std::string_view(argv[1])=="--selftest-interface-export"))) {
        try {
            using namespace oreslang::package_interface;
            const std::string mode=argv[2];
            auto interface_bytes=[](const std::string& name,const std::string& function,const std::string& signature) {
                std::vector<std::uint8_t> bytes={'O','R','E','S','I',0,1};
                auto str=[&](const std::string& v){
                    const auto n=static_cast<std::uint32_t>(v.size());
                    for(int i=3;i>=0;--i)bytes.push_back(static_cast<std::uint8_t>(n>>(8*i)));
                    bytes.insert(bytes.end(),v.begin(),v.end());
                };
                str(name);str("atto-llvm-1");str("llvm-aot-v1");str("ownership-strict-v1");
                bytes.insert(bytes.end(),{0,0,0,2});
                str(name);bytes.push_back(0);str(name);str("");
                str(name);bytes.push_back(1);str(function);str(signature);
                return bytes;
            };
            auto fixture=[&](const std::string& name,const std::string& signature,const std::string& release="1") {
                const auto bytes=interface_bytes(name,"value",signature);
                DependencyPin pin{name,"fixture/"+name+"@"+release,"atto-llvm-1","llvm-aot-v1",
                    "ownership-strict-v1",{{name,sha256(bytes)}}};
                return admit(pin,{{name,bytes}});
            };
            if(argc==4) {
                if(mode!="cart1"&&mode!="cart2"&&mode!="tax1"&&mode!="stale"&&mode!="signature")
                    throw std::runtime_error("invalid provider fixture mode");
                const std::string module=mode=="tax1"?"tax":"cart";
                const std::string release=mode=="cart2"?"2":"1";
                const std::string digest=mode=="cart2"?
                    "3a9d01af5bc8e28d52eda9d078ea5332ab51e74fc926509d5b48b69244771cf9":
                    mode=="tax1"?"e3e4ff40c5186d4fa954d5365822da31ace6ded224eb699eb983cff787cc672b":
                    "fc0daa1f1811debe52a4caca93b91b0d4fd2a1b86f2a9a82c2e827220475e3c7";
                const auto proof=fixture(module,mode=="signature"?"():bool":"():int",release);
                const ScalarLogicalSlotPin slot{"fixture/app",module,
                    "fixture/"+module+"@"+(mode=="stale"?"2":release),
                    "atto-llvm-1","ownership-strict-v1"};
                const auto identity=capture_source_identity(argv[3],65536,"provider fixture source exceeds limit");
                const auto bytes=read_regular_source(argv[3],65536,"provider fixture source exceeds limit",nullptr,&identity);
                require_valid_source_utf8(bytes);
                const auto ir=oreslang::emit_verified_scalar_namespace_provider(
                    bytes,digest,{proof,slot,module},module,"value");
                if (std::string_view(argv[1])=="--selftest-interface-export") {
                    // The same independently pinned fixture and checked provider
                    // path must succeed before projecting any interface bytes.
                    auto declaration=oreslang::parse_unresolved_program(bytes);
                    const auto& fn=declaration.functions.at(0);
                    // The checked provider path above admits only this scalar ABI.
                    if (declaration.module!=module || !fn.exported || fn.name!="value" ||
                        fn.return_type!=oreslang::ScalarType::I64 || !fn.parameters.empty())
                        throw std::runtime_error("unexpected checked scalar interface");
                    const auto projected=interface_bytes(declaration.module,fn.name,"():int");
                    if (projected!=interface_bytes(module,"value","():int"))
                        throw std::runtime_error("fixture interface projection mismatch");
                    std::cout.write(reinterpret_cast<const char*>(projected.data()),
                                    static_cast<std::streamsize>(projected.size()));
                } else std::cout<<ir;
                std::cout.flush();
                return std::cout?0:1;
            }
            auto cart=fixture("cart",mode=="signature"?"():bool":"():int");
            auto tax=fixture("tax","():int");
            ScalarLogicalSlotPin cart_slot{"fixture/app","cart",
                mode=="stale"?"fixture/cart@2":"fixture/cart@1","atto-llvm-1","ownership-strict-v1"};
            ScalarLogicalSlotPin tax_slot{"fixture/app","tax","fixture/tax@1","atto-llvm-1","ownership-strict-v1"};
            std::string source="import namespace cart from \"cart\"; import namespace tax from \"tax\"; pub fnc main(): int { return cart.value() + tax.value(); }";
            if(mode=="missing")source.replace(source.find("cart.value"),10,"cart.unknown");
            else if(mode=="arity")source.replace(source.find("cart.value()"),12,"cart.value(1)");
            else if(mode!="ok"&&mode!="stale"&&mode!="signature")throw std::runtime_error("invalid fixture mode");
            std::cout<<oreslang::emit_verified_scalar_namespace_consumer(source,
                {{cart,cart_slot,"cart"},{tax,tax_slot,"tax"}});
            return 0;
        } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 65;}
    }
#endif

    // Explicit isolated native scalar proof: incompatible with all other
    // targets, actor/RT policies and import or ownership capability grants.
    // No fallback to the ordinary CLI on rejection.
    if (argc > 1 && std::string_view(argv[1]) == "--named-recursive-scalar-v1") {
        try {
            if (argc!=3 || std::filesystem::path(argv[2]).extension()!=".atto")
                throw std::invalid_argument("usage: --named-recursive-scalar-v1 source.atto");
            const auto identity=capture_source_identity(argv[2],16384,"named stage source exceeds limit");
            const auto source=read_regular_source(argv[2],16384,"named stage source exceeds limit",nullptr,&identity);
            require_valid_source_utf8(source);
            const auto plan=oreslang::parse_named_recursive_scalar(source);
            const auto ir=oreslang::backend::named_recursive::emit(plan.stage,plan.input);
            if(!ir)throw std::runtime_error("E_NAMED_STAGE_GRAPH: rejected before LLVM emission");
            std::cout<<*ir;
            std::cout.flush();
            return std::cout?0:1;
        }catch(const std::exception& e){
            print_safe_diagnostic(std::cerr,e.what(),512);
            std::cerr<<'\n';
            return 2;
        }
    }
    if (argc > 1 && std::string_view(argv[1]) == "--typed-overflow-recovery-v1") {
        try {
            if (argc != 3 || std::filesystem::path(argv[2]).extension() != ".atto")
                throw std::invalid_argument("usage: --typed-overflow-recovery-v1 source.atto");
            const auto source = read_regular_source(argv[2], 16384, "typed recovery source exceeds limit");
            require_valid_source_utf8(source);
            const auto ir = oreslang::typed_overflow_v1::compile(source);
            std::cout << ir;
            std::cout.flush();
            return std::cout ? 0 : 1;
        } catch (const std::exception& e) {
            print_safe_diagnostic(std::cerr,e.what(),512);
            std::cerr << '\n';
            return 2;
        }
    }
    if (argc > 1 && (std::string_view(argv[1]) == "--local-scalar-channel-v1" ||
                     std::string_view(argv[1]) == "--local-scalar-channel-ir-v1")) {
        try {
            if (argc != 3 || std::filesystem::path(argv[2]).extension() != ".atto")
                throw std::invalid_argument("usage: --local-scalar-channel-v1|--local-scalar-channel-ir-v1 source.atto");
            auto source = read_regular_source(argv[2], 16384, "scalar channel source exceeds limit");
            require_valid_source_utf8(source);
            std::cout << (std::string_view(argv[1]) == "--local-scalar-channel-ir-v1"
                              ? oreslang::scalar_channel::compile_ir(source)
                              : oreslang::scalar_channel::compile(source));
            std::cout.flush();
            return std::cout ? 0 : 1;
        } catch (const std::exception& e) {
            print_safe_diagnostic(std::cerr, e.what(), 512);
            std::cerr << '\n';
            return 2;
        }
    }
    // Check portable static select arms, then emit ordinary verified IR for the
    // lowered scalar program.
    if (argc > 1 && std::string_view(argv[1]) == "--select-arms-v1") {
        try {
            if (argc != 3 || std::filesystem::path(argv[2]).extension() != ".atto")
                throw std::invalid_argument("usage: --select-arms-v1 source.atto");
            const auto source = read_regular_source(argv[2], 65536, "select arms source exceeds limit");
            require_valid_source_utf8(source);
            std::cout << oreslang::emit_verified_llvm_ir(
                oreslang::parse_program(atto::select_arms_v1::lower(source)));
            std::cout.flush();
            return std::cout ? 0 : 1;
        } catch (const std::exception& e) {
            print_safe_diagnostic(std::cerr, e.what(), 512);
            std::cerr << '\n';
            return 2;
        }
    }
    if (argc > 1 && std::string_view(argv[1]) == "--counted-ready-v1") {
        try {
            if (argc != 3 || std::filesystem::path(argv[2]).extension() != ".atto")
                throw std::invalid_argument("usage: --counted-ready-v1 source.atto");
            auto source = read_regular_source(argv[2], 65536, "counted source exceeds limit");
            require_valid_source_utf8(source);
            std::cout << oreslang::counted_ready::compile(source);
            std::cout.flush();
            return std::cout ? 0 : 1;
        } catch (const std::exception& e) {
            print_safe_diagnostic(std::cerr,e.what(),512);
            std::cerr << '\n';
            return 2;
        }
    }
    if (argc > 1 && (std::string_view(argv[1]) == "--durable-counter-actor-v1" || std::string_view(argv[1]) == "--durable-scalar-codec-v1")) {
        try {
            if (argc != 3 || std::filesystem::path(argv[2]).extension() != ".atto")
                throw std::invalid_argument(std::string("usage: ")+argv[1]+" source.atto");
            const auto text = read_regular_source(argv[2], 16384, "durable source exceeds limit");
            const auto ir = std::string_view(argv[1]) == "--durable-scalar-codec-v1" ? oreslang::emit_durable_scalar_v1_ir(text) : oreslang::emit_durable_counter_v1_ir(text);
            std::cout << ir;
            std::cout.flush();
            return std::cout ? 0 : 1;
        } catch (const std::exception& e) {
            print_safe_diagnostic(std::cerr,e.what(),512);
            std::cerr << '\n';
            return 2;
        }
    }
    // Separate opt-in mode: exact single-source admission, no ordinary
    // parser fallback, no partial IR on rejected proof.
    if (argc >= 2 && std::string_view(argv[1]) == "--verify=strict") {
        const bool print_i64 = argc == 4 && std::string_view(argv[2]) == "--print-i64";
        if (argc != 3 && !print_i64) {
            std::cerr << "E_VERIFY_UNSUPPORTED: strict mode needs [--print-i64] and one source path\n";
            return 1;
        }
        try {
            const char* strict_path = argv[argc - 1];
            constexpr std::size_t cap = 8u * 1024u * 1024u;
            const auto identity = capture_source_identity(strict_path,cap,"strict source exceeds limit");
            SourceIdentity actual;
            const auto text = read_regular_source(strict_path,cap,"strict source exceeds limit",&actual,&identity);
            require_valid_source_utf8(text);
            auto program=oreslang::parse_verified_strict_i64(text);
            const auto ir=oreslang::emit_verified_llvm_ir(program, false, false, false, {}, false, {}, {}, false, nullptr, false, print_i64);
            std::cout << ir;
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "oreslang-llvmc: " << error.what() << '\n';
            return 1;
        }
    }

    if (argc == 2 && std::string_view(argv[1]) == "--selftest-native-log-info-ir") {
        try {
            auto program = oreslang::parse_program(
                "pub fnc main(): int { "
                "using telemetry.span(\"hammer\") as span {"
                "log.info(\"hammer.started\"); log.info(\"hammer.finished\");"
                "} return 42; }");
            const std::vector<oreslang::CheckedSourceRoutineV1> routines = {
                {"main", 0, "rid_d5f8e146ba97430dac6bf17430477e2a"}
            };
            const std::vector<oreslang::CheckedLogSiteV1> sites = {
                {"main", 0, "hammer.started",
                    "rid_d5f8e146ba97430dac6bf17430477e2a",
                    "sid_652e1632e7464fdb936fc40fe24f1c7b"},
                {"main", 0, "hammer.finished",
                    "rid_d5f8e146ba97430dac6bf17430477e2a",
                    "sid_77777777777777777777777777777777"}
            };
            const auto ir = oreslang::emit_verified_llvm_ir(
                program, false, false, false, "", false, routines, sites);
            if (ir.find("ores_native_telemetry_span_begin") == std::string::npos ||
                ir.find("ores_native_telemetry_log_info") == std::string::npos ||
                ir.find("atto.source.site_id.v1") == std::string::npos ||
                ir.find("sid_652e1632e7464fdb936fc40fe24f1c7b") == std::string::npos ||
                ir.find("sid_77777777777777777777777777777777") == std::string::npos) {
                std::cerr << "native source log callsite/IDs not present in guest LLVM IR\n";
                return 2;
            }
            auto rejected = [&](const std::vector<oreslang::CheckedLogSiteV1>& proposed) {
                try {
                    (void)oreslang::emit_verified_llvm_ir(
                        program, false, false, false, "", false, routines, proposed);
                    return false;
                } catch (const std::runtime_error&) { return true; }
            };
            auto wrong = sites;
            wrong[0].site_id = "rid_652e1632e7464fdb936fc40fe24f1c7b";
            auto duplicate = sites;
            duplicate[1].site_id = duplicate[0].site_id;
            auto stale = sites;
            stale[0].message = "stale.source.site";
            auto foreign = sites;
            foreign[0].routine_id = "rid_99999999999999999999999999999999";
            if (!rejected({}) || !rejected(wrong) || !rejected(duplicate) ||
                !rejected(stale) || !rejected(foreign) ||
                !rejected({sites[0]})) {
                std::cerr << "native LLVM source logging admitted stale/wrong site identities\n";
                return 2;
            }
            try {
                (void)oreslang::parse_program(
                    "pub fnc main(): int { log.info(42); return 42; }");
                std::cerr << "dynamic source logging was incorrectly admitted\n";
                return 2;
            } catch (const std::runtime_error&) { }
            // A guest-owned log parameter must never hijack or spoof the
            // compiler-owned static logger's site authority.
            try {
                auto shadow = oreslang::parse_program(
                    "pub fnc main(int log): int {"
                    " log.info(\"hammer.started\"); return 42; }");
                (void)oreslang::emit_verified_llvm_ir(
                    shadow, false, false, false, "", false,
                    {{"main", 1, "rid_d5f8e146ba97430dac6bf17430477e2a"}},
                    {{"main", 1, "hammer.started",
                      "rid_d5f8e146ba97430dac6bf17430477e2a",
                      "sid_652e1632e7464fdb936fc40fe24f1c7b"}});
                std::cerr << "guest log shadowing was incorrectly admitted\n";
                return 2;
            } catch (const std::runtime_error&) { }
            // Flattened imports may no longer be present in Program.imports.
            // Never assign root-unit routine IDs to compiler-qualified
            // functions from a different .atto source file.
            try {
                auto foreign = oreslang::parse_program(
                    "pub fnc foreign(): int { return 42; }");
                foreign.functions.front().name = "__ores_module_1.foreign";
                (void)oreslang::emit_verified_llvm_ir(
                    foreign, false, false, false, "", false,
                    {{"__ores_module_1.foreign", 0,
                      "rid_d5f8e146ba97430dac6bf17430477e2a"}}, {});
                std::cerr << "imported function accepted root source identity\n";
                return 2;
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()).find("single-unit")
                        == std::string_view::npos) throw;
            }
            // Manifest `main(int):int` must never authorize a different
            // typed function just because its name and arity match.
            auto rejects_wrong_signature = [&](const auto& mutate) {
                auto candidate = oreslang::parse_program(
                    "pub fnc main(int n): int { return n; }");
                mutate(candidate.functions.front());
                try {
                    (void)oreslang::emit_verified_llvm_ir(
                        candidate, false, false, false, "", false,
                        {{"main", 1, "rid_d5f8e146ba97430dac6bf17430477e2a"}}, {});
                    return false;
                } catch (const std::runtime_error& error) {
                    return std::string_view(error.what()).find("exact int-only")
                        != std::string_view::npos;
                }
            };
            if (!rejects_wrong_signature([](oreslang::Function& fn) {
                    fn.parameters.front().scalar_type = oreslang::ScalarType::Bool;
                }) ||
                !rejects_wrong_signature([](oreslang::Function& fn) {
                    fn.parameters.front().mode = oreslang::Parameter::Mode::Borrow;
                }) ||
                !rejects_wrong_signature([](oreslang::Function& fn) {
                    fn.return_type = oreslang::ScalarType::Bool;
                }) ||
                !rejects_wrong_signature([](oreslang::Function& fn) {
                    fn.returns_void = true;
                }) ||
                !rejects_wrong_signature([](oreslang::Function& fn) {
                    fn.parameters.front().pending_type_alias = "Other";
                })) {
                std::cerr << "native LLVM source IDs admitted mismatched typed callable signature\n";
                return 2;
            }
            std::cout << "LLVM_NATIVE_LOG_INFO_GUEST_IR_PASS\n";
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "LLVM guest static log selftest failed: ";
            print_safe_diagnostic(std::cerr, error.what(), 160);
            std::cerr << '\n';
            return 2;
        }
    }
    // Internal exact-frontend + LLVM IR regression; not a public source ID
    // authoring interface, not a native executable/OTel/JIT proof.
    if (argc == 2 && std::string_view(argv[1]) == "--selftest-source-routine-ir") {
        try {
            auto program = oreslang::parse_program(
                "pub fnc main(): int { return 42; }");
            const std::vector<oreslang::CheckedSourceRoutineV1> ok = {
                {"main", 0, "rid_d5f8e146ba97430dac6bf17430477e2a"}
            };
            auto emitted = oreslang::emit_verified_llvm_ir(
                program, false, false, false, "", false, ok);
            if (emitted.find("atto.source.routine_id.v1") == std::string::npos ||
                emitted.find("rid_d5f8e146ba97430dac6bf17430477e2a") ==
                    std::string::npos) {
                std::cerr << "native LLVM source ID metadata was not emitted\n";
                return 2;
            }
            auto rejects = [&](std::vector<oreslang::CheckedSourceRoutineV1> ids) {
                try {
                    (void)oreslang::emit_verified_llvm_ir(
                        program, false, false, false, "", false, ids);
                    return false;
                } catch (const std::runtime_error&) {
                    return true;
                }
            };
            if (!rejects({{"main", 0,
                    "sid_d5f8e146ba97430dac6bf17430477e2a"}}) ||
                !rejects({{"other", 0,
                    "rid_d5f8e146ba97430dac6bf17430477e2a"}}) ||
                !rejects({{"main", 0,
                    "rid_d5f8e146ba97430dac6bf17430477e2a"},
                    {"main", 0,
                    "rid_d5f8e146ba97430dac6bf17430477e2a"}})) {
                std::cerr << "invalid native LLVM source ID binding admitted\n";
                return 2;
            }
            std::cout << "LLVM_SOURCE_ID_COMPILER_IR_METADATA_PASS\n";
            return 0;
        } catch (const std::exception& error) {
            std::cerr << "native LLVM source ID compiler test failed: ";
            print_safe_diagnostic(std::cerr, error.what(), 160);
            std::cerr << '\n';
            return 2;
        }
    }
    bool stable_local_scalar_modules = false;
    bool experimental_owned_int = false;
    bool experimental_nominal_enum_v1 = false;
    bool experimental_rt_scalar_loop = false;
    bool experimental_pointer_int_aot = false;
    bool bounded_guest_recursion = false;
    bool experimental_static_ffi_i64 = false;
    bool static_ffi_i64_capability = false;
    bool actor_region_v1_guest = false; // opt-in compiler-backed native class proof
    bool actor_region_v2_guest = false; // two-owner guarded-return cleanup
    bool wasm32_target = false;
    bool owner_backed_inverted_abi = false;
    bool cortex_m_target = false;
    std::string hosted_linux_triple;
    bool android_aarch64_target = false;
    bool tenant_vm_guest = false;
    bool atto_scalar_actor_abi = false;
    bool target_seen = false;
    enum class BuildProfile { Dev, Release, StrictAot, HardRt };
    BuildProfile build_profile = BuildProfile::Dev;
    bool build_profile_seen = false;
    bool freestanding = false;
    // 0 = historical native behavior, 1/2 = explicit Atto callable grammar.
    int language_version = 0;
    bool language_version_seen = false;
    bool native_hard_rt_profile = false;
    bool profile_seen = false;
    std::optional<oreslang::frontend::LibraryProfile> library_profile;
    bool library_profile_seen = false;
    bool allocator_provider_seen = false;
    bool bounded_allocator_provider = false;
    bool rt_check_only = false;
    bool analyze_only = false;
    bool emit_scalar_effect_ir = false;
    bool experimental_ebpf_xdp_ir = false;
    std::string deployment_profile;
    bool frontend_check_only = false;
    bool emit_protocol_actors = false;
    bool gpu_g1_kernel_ir = false;
    bool gpu_g1_other_option = false;
    bool rt_entry_seen = false;
    bool rt_report_seen = false;
    bool constraint_descriptors_only = false;
    bool verify_actor_source_set_only = false;
    bool verify_actor_headers_only = false;
    bool expected_source_set_seen = false;
    std::string expected_source_set_sha;
    bool mcp_descriptors_only = false;
    bool mcp_embed_descriptors = false;
    std::string rt_entry = "main/0";
    std::string rt_report_path;
    bool tree_shake = false;
    bool source_log_manifest_seen = false;
    std::string source_log_manifest_path;
    bool sealed_scalar_aot = false;
    bool sealed_class_fields_aot = false;
    bool actor_region_v1_aot = false;
    bool isolate_entry_seen = false;
    std::string isolate_entry;
    // The scheduler's UNTRUSTED label is NOT a native memory boundary.
    // A requested hostile-tenant profile must never become trusted AOT.
    bool tenant_execution_seen = false;
    bool untrusted_tenant_execution = false;
    std::vector<std::string> tree_shake_roots;
    std::string actor_state_manifest_path;
    std::string upgrade_from_path;
    std::string actor_abi_path;
    std::string actor_interface_path;
    const char* path = nullptr;
    // Host-only severity policy: last CLI flag overrides the environment.
    const char* envLevel = std::getenv("ORES_CORE_LOG_LEVEL");
    std::string coreLogLevel = envLevel ? envLevel : "off";
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        // This opt-in backend retains the legacy compiler flag decoder.
        if (arg == "--actor-region-v2-guest") {
            if (actor_region_v2_guest) {
                std::cerr << "duplicate actor-region-v2-guest option\n";
                return 2;
            }
            actor_region_v2_guest = true;
            continue;
        }
        if (arg == "--actor-region-v1-guest") {
            if (actor_region_v1_guest) {
                std::cerr << "duplicate actor-region-v1-guest option\n";
                return 2;
            }
            actor_region_v1_guest = true;
            continue; // Keep the existing flag decoder byte-for-byte unchanged.
        }
        if (!arg.empty() && arg[0] == '-' && arg != "--gpu-g1-kernel-ir")
            gpu_g1_other_option = true;
        if (arg == "--language-version" || arg.rfind("--language-version=", 0) == 0) {
            if (language_version_seen) {
                std::cerr << "E_LANGUAGE_VERSION: duplicate version selector\n";
                return 2;
            }
            language_version_seen = true;
            std::string value;
            if (arg == "--language-version") {
                if (i + 1 >= argc) {
                    std::cerr << "E_LANGUAGE_VERSION: expected 1 or 2\n";
                    return 2;
                }
                value = argv[++i];
            } else {
                value = arg.substr(std::string_view("--language-version=").size());
            }
            if (value != "1" && value != "2") {
                std::cerr << "E_LANGUAGE_VERSION: expected 1 or 2\n";
                return 2;
            }
            language_version = value == "1" ? 1 : 2;
        } else if (arg.rfind("--allocator-provider=", 0) == 0) {
            if (allocator_provider_seen) {
                std::cerr << "duplicate allocator-provider option\n";
                return 2;
            }
            allocator_provider_seen = true;
            const std::string provider =
                arg.substr(std::string_view("--allocator-provider=").size());
            if (provider != "bounded-arena") {
                std::cerr << "unsupported allocator provider: " << provider
                          << " (expected bounded-arena)\n";
                return 2;
            }
            bounded_allocator_provider = true;
        } else if (arg.rfind("--library-profile=", 0) == 0) {
            if (library_profile_seen) {
                std::cerr << "duplicate library-profile option\n";
                return 2;
            }
            library_profile_seen = true;
            const std::string profile =
                arg.substr(std::string_view("--library-profile=").size());
            library_profile = oreslang::frontend::parse_library_profile(profile);
            if (!library_profile.has_value()) {
                std::cerr << "unsupported library profile: " << profile
                          << " (expected core or std)\n";
                return 2;
            }
        } else if (arg.rfind("--aot-profile=", 0) == 0) {
            if (sealed_scalar_aot || sealed_class_fields_aot || actor_region_v1_aot) {
                std::cerr << "duplicate AOT profile option\n"; return 2;
            }
            const std::string profile = arg.substr(std::string_view("--aot-profile=").size());
            if (profile == "sealed-scalar-v1") {
                sealed_scalar_aot = true;
            } else if (profile == "sealed-class-fields-v1") {
                sealed_class_fields_aot = true;
            } else if (profile == "actor-region-v1") {
                actor_region_v1_aot = true;
            } else {
                std::cerr << "unsupported AOT profile (expected sealed-scalar-v1, sealed-class-fields-v1 or actor-region-v1)\n";
                return 2;
            }
        } else if (arg.rfind("--profile=", 0) == 0) {
            if (profile_seen) { std::cerr << "duplicate profile option\n"; return 2; }
            profile_seen = true;
            const std::string profile = arg.substr(std::string_view("--profile=").size());
            if (profile != "native-hard-rt") {
                std::cerr << "unsupported native compiler profile: " << profile << '\n';
                return 2;
            }
            native_hard_rt_profile = true;
        } else if (arg == "--analyze") {
            if (analyze_only) { std::cerr << "duplicate analyze option\n"; return 2; }
            analyze_only = true;
        } else if (arg == "--experimental-ebpf-xdp-ir") {
            if (experimental_ebpf_xdp_ir) {
                std::cerr << "duplicate experimental eBPF XDP IR option\n"; return 2;
            }
            experimental_ebpf_xdp_ir = true;
        } else if (arg == "--emit-scalar-effect-ir") {
            if (emit_scalar_effect_ir) { std::cerr << "duplicate effect-IR option\n"; return 2; }
            emit_scalar_effect_ir = true;
        } else if (arg == "--emit-protocol-actors") {
            if (emit_protocol_actors) { std::cerr << "duplicate protocol artifact option\n"; return 2; }
            emit_protocol_actors = true;
        } else if (arg == "--check") {
            if (frontend_check_only) { std::cerr << "duplicate check option\n"; return 2; }
            frontend_check_only = true;
        } else if (arg == "--gpu-g1-kernel-ir") {
            if (gpu_g1_kernel_ir) { std::cerr << "duplicate gpu-g1-kernel-ir option\n"; return 2; }
            gpu_g1_kernel_ir = true;
        } else if (arg == "--rt-check") {
            if (rt_check_only) { std::cerr << "duplicate rt-check option\n"; return 2; }
            rt_check_only = true;
            native_hard_rt_profile = true;
        } else if (arg.rfind("--rt-entry=", 0) == 0) {
            if (rt_entry_seen) { std::cerr << "duplicate rt-entry option\n"; return 2; }
            rt_entry_seen = true;
            rt_entry = arg.substr(std::string_view("--rt-entry=").size());
            if (rt_entry.empty()) { std::cerr << "rt-entry cannot be empty\n"; return 2; }
        } else if (arg.rfind("--rt-report=", 0) == 0) {
            if (rt_report_seen) { std::cerr << "duplicate rt-report option\n"; return 2; }
            rt_report_seen = true;
            rt_report_path = arg.substr(std::string_view("--rt-report=").size());
            if (rt_report_path.empty()) { std::cerr << "rt-report path cannot be empty\n"; return 2; }
        } else if (arg == "--mcp-descriptors") {
            if (mcp_descriptors_only) {
                std::cerr << "duplicate mcp-descriptors option\n";
                return 2;
            }
            mcp_descriptors_only = true;
        } else if (arg == "--mcp-embed-descriptors") {
            if (mcp_embed_descriptors) {
                std::cerr << "duplicate mcp-embed-descriptors option\n";
                return 2;
            }
            mcp_embed_descriptors = true;
        } else if (arg == "--constraint-descriptors") {
            if (constraint_descriptors_only) {
                std::cerr << "duplicate constraint-descriptors option\n";
                return 2;
            }
            constraint_descriptors_only = true;
        } else if (arg == "--verify-actor-source-set-only") {
            if (verify_actor_source_set_only) {
                std::cerr << "duplicate actor source-set verification option\n";
                return 2;
            }
            verify_actor_source_set_only = true;
        } else if (arg == "--verify-actor-headers-only") {
            if (verify_actor_headers_only) {
                std::cerr << "duplicate actor header verification option\n";
                return 2;
            }
            verify_actor_headers_only = true;
        } else if (arg.rfind("--expected-source-set-git-sha=", 0) == 0) {
            if (expected_source_set_seen) {
                std::cerr << "duplicate trusted source-set SHA option\n";
                return 2;
            }
            expected_source_set_seen = true;
            expected_source_set_sha =
                arg.substr(std::string("--expected-source-set-git-sha=").size());
        } else if (arg == "--release" || arg == "--strict-aot" || arg == "--hard-rt") {
            if (build_profile_seen) {
                std::cerr << "--release, --strict-aot and --hard-rt are mutually exclusive\n";
                return 2;
            }
            build_profile_seen = true;
            if (arg == "--release") build_profile = BuildProfile::Release;
            else if (arg == "--strict-aot") build_profile = BuildProfile::StrictAot;
            else build_profile = BuildProfile::HardRt;
        } else if (arg.rfind("--target-os=", 0) == 0) {
            // Selects platform-variant library units such as std/path.
            const std::string os = arg.substr(std::string_view("--target-os=").size());
            if (os == "windows") {
                oreslang::frontend::selected_library_target_os() =
                    oreslang::frontend::LibraryTargetOs::Windows;
            } else if (os == "linux" || os == "macos" || os == "posix" || os == "freebsd") {
                oreslang::frontend::selected_library_target_os() =
                    oreslang::frontend::LibraryTargetOs::Posix;
            } else {
                std::cerr << "unknown --target-os (expected linux|macos|freebsd|posix|windows)\n";
                return 2;
            }
        } else if (arg == "--freestanding") {
            if (freestanding) { std::cerr << "duplicate --freestanding\n"; return 2; }
            freestanding = true;
        } else if (arg.rfind("--deployment-profile=", 0) == 0) {
            // Deployment profiles are stronger than architecture triples:
            // generic host IR is never evidence of a qualified XDP, Linux
            // carrier, FPGA or ASIC artifact. Until a certified emitter and
            // its independent validators exist, refuse before source I/O.
            if (!deployment_profile.empty()) {
                std::cerr << "duplicate deployment profile option\n"; return 2;
            }
            try {
                const auto profile = oreslang::DeploymentProfile::parse(
                    arg.substr(std::string_view("--deployment-profile=").size()));
                deployment_profile = std::string(profile.name());
            } catch (const std::exception& error) {
                std::cerr << error.what() << '\n';
                return 2;
            }
        } else if (arg.rfind("--core-log-level=", 0) == 0) {
            coreLogLevel = arg.substr(std::string_view("--core-log-level=").size());
        } else if (arg == "--guest-abi=atto-wasm-actor-v1") {
            if (atto_scalar_actor_abi) { std::cerr << "duplicate Atto scalar actor ABI selector\n"; return 2; }
            atto_scalar_actor_abi = true;
        } else if (arg == "--guest-abi=tenant-vm") {
            tenant_vm_guest = true;
        } else if (arg == "--no-core-log") {
            coreLogLevel = "off";
        } else if (arg == "--experimental-stable-local-scalar-modules") {
            if (stable_local_scalar_modules) { std::cerr << "duplicate stable local module option\n"; return 2; }
            stable_local_scalar_modules = true;
        } else if (arg == "--experimental-rt-scalar-loop") {
            if (experimental_rt_scalar_loop) {
                std::cerr << "duplicate rt scalar loop option\n"; return 2;
            }
            experimental_rt_scalar_loop = true;
        } else if (arg == "--bounded-guest-recursion") {
            if (bounded_guest_recursion) {
                std::cerr << "duplicate bounded guest recursion option\n"; return 2;
            }
            bounded_guest_recursion = true;
        } else if (arg == "--experimental-nominal-enum-v1") {
            if (experimental_nominal_enum_v1) {
                std::cerr << "duplicate nominal enum v1 option\n"; return 2;
            }
            experimental_nominal_enum_v1 = true;
        } else if (arg == "--experimental-static-ffi-i64-aot") {
            if (experimental_static_ffi_i64) {
                std::cerr << "duplicate static FFI i64 AOT option\n"; return 2;
            }
            experimental_static_ffi_i64 = true;
        } else if (arg == "--ffi-grant=atto.math.i64.v1") {
            if (static_ffi_i64_capability) {
                std::cerr << "duplicate static FFI capability\n"; return 2;
            }
            static_ffi_i64_capability = true;
        } else if (arg == "--experimental-pointer-int-aot") {
            if (experimental_pointer_int_aot) {
                std::cerr << "duplicate Pointer<int> AOT option\n"; return 2;
            }
            experimental_pointer_int_aot = true;
        } else if (arg == "--experimental-owned-int") {
            if (experimental_owned_int) { std::cerr << "duplicate owned-int option\n"; return 2; }
            experimental_owned_int = true;
        } else if (arg == "--owner-backed-inverted-abi") {
            if (owner_backed_inverted_abi) {
                std::cerr << "duplicate owner-backed inverted ABI option\n";
                return 2;
            }
            owner_backed_inverted_abi = true;
        } else if (arg.rfind("--source-log-ids=", 0) == 0) {
            if (source_log_manifest_seen) {
                std::cerr << "duplicate source-log-ids option\n";
                return 2;
            }
            source_log_manifest_seen = true;
            source_log_manifest_path =
                arg.substr(std::string_view("--source-log-ids=").size());
            if (source_log_manifest_path.empty()) {
                std::cerr << "source-log-ids path cannot be empty\n";
                return 2;
            }
        } else if (arg.rfind("--tenant-execution=", 0) == 0) {
            if (tenant_execution_seen) {
                std::cerr << "duplicate tenant execution policy\n";
                return 2;
            }
            tenant_execution_seen = true;
            const auto policy = arg.substr(std::string("--tenant-execution=").size());
            if (policy == "trusted") {
                untrusted_tenant_execution = false;
            } else if (policy == "untrusted") {
                untrusted_tenant_execution = true;
            } else {
                std::cerr << "invalid tenant execution policy (expected trusted|untrusted)\n";
                return 2;
            }
        } else if (arg.rfind("--isolate-entry=", 0) == 0) {
            if (isolate_entry_seen) { std::cerr << "duplicate isolate entry\n"; return 2; }
            isolate_entry_seen = true;
            isolate_entry = arg.substr(std::string("--isolate-entry=").size());
            if (isolate_entry.empty()) { std::cerr << "empty isolate entry\n"; return 2; }
        } else if (arg.rfind("--actor-abi=", 0) == 0 || arg.rfind("--actor-interface=", 0) == 0) {
            auto& option = arg[8] == 'a' ? actor_abi_path : actor_interface_path;
            if (!option.empty()) { std::cerr << "duplicate actor interface option\n"; return 2; }
            option = arg.substr(arg.find('=') + 1);
            if (option.empty()) { std::cerr << "actor interface option needs a path\n"; return 2; }
        } else if (arg.rfind("--actor-state-manifest=", 0) == 0 ||
                   arg.rfind("--upgrade-from=", 0) == 0) {
            auto& option = arg[2] == 'a' ? actor_state_manifest_path : upgrade_from_path;
            if (!option.empty()) { std::cerr << "duplicate actor upgrade option\n"; return 2; }
            option = arg.substr(arg.find('=') + 1);
            if (option.empty()) { std::cerr << "actor upgrade option needs a path\n"; return 2; }
        } else if (arg == "--tree-shake") {
            if (tree_shake) { std::cerr << "duplicate tree-shake option\n"; return 2; }
            tree_shake = true;
        } else if (arg.rfind("--tree-shake-root=", 0) == 0) {
            const std::string root = arg.substr(18);
            if (root.empty()) { std::cerr << "empty tree-shake root\n"; return 2; }
            tree_shake_roots.push_back(root);
        } else if (arg.rfind("--target=", 0) == 0) {
            if (target_seen) { std::cerr << "duplicate target option\n"; return 2; }
            target_seen = true;
            const std::string target = arg.substr(9);
            if (target == "host") {
                // Historical default: host triple and ABI remain inferred downstream.
            } else if (target == "thumbv7m-none-eabi") {
                cortex_m_target = oreslang::TargetAbi::parse(target).experimental_cortexm_ir();
            } else if (target == "wasm32" || target == "wasm32-unknown-unknown") {
                wasm32_target = oreslang::TargetAbi::parse("wasm32-unknown-unknown").experimental_wasm32_ir();
            } else {
                try {
                    const auto profile = oreslang::TargetAbi::parse(target);
                    android_aarch64_target = profile.experimental_android_aarch64_scalar_ir();
                    if (android_aarch64_target || profile.experimental_hosted_linux_ir()) {
                        hosted_linux_triple = target;
                    } else {
                        std::cerr << "target has no certified IR/ABI lowering: " << target << '\n';
                        return 2;
                    }
                } catch (const std::invalid_argument&) {
                    std::cerr << "unknown target triple: " << target << '\n';
                    return 2;
                }
            }
        } else if (arg.rfind("--cpu=", 0) == 0) {
            std::cerr << "explicit CPU feature selection not implemented: " << arg << '\n';
            return 2;
        } else if (!arg.empty() && arg[0] != '-' && path == nullptr) path = argv[i];
        else { std::cerr << "unrecognized or duplicate option: " << arg << '\n'; return 2; }
    }
    // Only the plain native path emits the actor image these options describe.
    // Any other mode would ignore the check and look like it had passed.
    const bool actor_upgrade = !actor_state_manifest_path.empty() || !upgrade_from_path.empty();
    const bool actor_interface = !actor_abi_path.empty() || !actor_interface_path.empty();
    if (actor_upgrade || actor_interface) {
        bool plain = path != nullptr && !wasm32_target && !cortex_m_target;
        for (int i = 1; i < argc && plain; ++i) {
            const std::string_view arg(argv[i]);
            plain = arg[0] != '-' || arg.rfind("--target=", 0) == 0 ||
                    arg.rfind("--actor-state-manifest=", 0) == 0 ||
                    arg.rfind("--upgrade-from=", 0) == 0 || arg.rfind("--actor-abi=", 0) == 0 ||
                    arg.rfind("--actor-interface=", 0) == 0;
        }
        if (!plain) {
            std::cerr << (actor_upgrade ? "--actor-state-manifest and --upgrade-from"
                                        : "--actor-abi and --actor-interface")
                      << " require a native target "
                         "and no other compiler option\n";
            return 2;
        }
    }
    // The versioned scalar ABI is deliberately isolated from other experimental
    // selectors and cannot silently fall back to the legacy or multi-kind ABI.
    if (atto_scalar_actor_abi) {
        if (!wasm32_target || tenant_vm_guest || !path ||
            std::filesystem::path(path).extension() != ".atto") {
            std::cerr << "Atto scalar actor ABI requires --target=wasm32 and canonical .atto source\n";
            return 2;
        }
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (argv[i] == path || arg == "--target=wasm32" ||
                arg == "--target=wasm32-unknown-unknown" || arg == "--guest-abi=atto-wasm-actor-v1")
                continue;
            std::cerr << "Atto scalar actor ABI rejects additional compiler selectors\n";
            return 2;
        }
    }
    // Cross-host IR has not qualified the specialized host-only ABI paths.
    // Reject those selectors before source I/O rather than falling back to host IR.
    if (!hosted_linux_triple.empty() && (stable_local_scalar_modules ||
        experimental_owned_int || experimental_rt_scalar_loop || experimental_pointer_int_aot ||
        experimental_static_ffi_i64 || static_ffi_i64_capability || actor_region_v1_guest ||
        actor_region_v2_guest || tenant_vm_guest || native_hard_rt_profile || rt_check_only ||
        rt_entry_seen || rt_report_seen || constraint_descriptors_only || frontend_check_only ||
        gpu_g1_kernel_ir || verify_actor_source_set_only ||
        verify_actor_headers_only || expected_source_set_seen || source_log_manifest_seen ||
        sealed_scalar_aot || sealed_class_fields_aot || actor_region_v1_aot || isolate_entry_seen ||
        bounded_allocator_provider || freestanding || build_profile != BuildProfile::Dev)) {
        std::cerr << "hosted Linux cross target rejects unqualified compiler profile\n";
        return 2;
    }
    if (stable_local_scalar_modules &&
        (!target_seen || wasm32_target || cortex_m_target || tenant_vm_guest ||
         experimental_owned_int || experimental_rt_scalar_loop ||
         experimental_pointer_int_aot || experimental_static_ffi_i64 ||
         static_ffi_i64_capability || actor_region_v1_guest || actor_region_v2_guest ||
         native_hard_rt_profile || rt_check_only || rt_report_seen || rt_entry_seen ||
         frontend_check_only || gpu_g1_kernel_ir ||
         verify_actor_source_set_only || verify_actor_headers_only || expected_source_set_seen ||
         constraint_descriptors_only || tree_shake || !tree_shake_roots.empty() ||
         source_log_manifest_seen || isolate_entry_seen || bounded_allocator_provider ||
         sealed_scalar_aot || sealed_class_fields_aot || actor_region_v1_aot ||
         freestanding || build_profile != BuildProfile::Dev || library_profile_seen)) {
        std::cerr << "stable local scalar modules require isolated --target=host\n";
        return 2;
    }
    if (build_profile != BuildProfile::Dev) {
        const char* requested =
            build_profile == BuildProfile::Release ? "release" :
            build_profile == BuildProfile::StrictAot ? "strict-aot" : "hard-rt";
        std::cerr << requested
                  << " profile requires semantic reachability/tree shaking and final-artifact evidence; "
                  << "oreslang-llvmc currently emits IR only, so the profile is rejected rather than weakened\n";
        return 2;
    }
    if (freestanding && !cortex_m_target) {
        std::cerr << "--freestanding is currently admitted only with --target=thumbv7m-none-eabi\n";
        return 2;
    }
    // Fail before source loading, parsing or IR output: in-process LLVM AOT
    // has no native memory sandbox. The wasm32 source target also lacks a
    // certified Wasmtime/process worker broker in this compiler path.
    // Never silently downgrade an explicitly untrusted tenant to trusted.
    if (tenant_execution_seen && !isolate_entry_seen) {
        std::cerr << "tenant execution policy requires --isolate-entry\n";
        return 2;
    }
    if (untrusted_tenant_execution) {
        std::cerr << "TENANTVM_UNTRUSTED_SANDBOX_UNAVAILABLE: "
                     "no certified process/verified-memory sandbox for native "
                     "or wasm32 source tenant guests; no IR emitted\n";
        return 2;
    }
    if (emit_protocol_actors &&
            (frontend_check_only || wasm32_target || cortex_m_target ||
             tenant_vm_guest || experimental_owned_int || experimental_static_ffi_i64 ||
             static_ffi_i64_capability || experimental_pointer_int_aot ||
             experimental_rt_scalar_loop || tree_shake || !tree_shake_roots.empty() ||
             native_hard_rt_profile || rt_check_only || rt_entry_seen || rt_report_seen ||
             allocator_provider_seen || library_profile_seen || constraint_descriptors_only ||
             actor_region_v1_guest || actor_region_v2_guest || sealed_scalar_aot ||
             sealed_class_fields_aot || actor_region_v1_aot || isolate_entry_seen ||
             source_log_manifest_seen || verify_actor_source_set_only ||
             verify_actor_headers_only || expected_source_set_seen || gpu_g1_kernel_ir)) {
        std::cerr << "--emit-protocol-actors requires the standalone host protocol profile\n";
        return 2;
    }
    if (frontend_check_only &&
            (rt_check_only || rt_report_seen || rt_entry_seen || native_hard_rt_profile ||
             tree_shake || !tree_shake_roots.empty() || constraint_descriptors_only ||
             experimental_owned_int || experimental_rt_scalar_loop ||
             target_seen || allocator_provider_seen || tenant_execution_seen)) {
        std::cerr << "--check is frontend-only and cannot be combined with codegen, "
                     "real-time reports, target, or experimental options\n";
        return 2;
    }
    // Source-set integrity is an independent read-only admission: it never
    // calls the actor parser, emits IR, or grants a mailbox/critical capability.
    // The expected Git SHA must come from an independently trusted CI plan.
    if (verify_actor_source_set_only || verify_actor_headers_only ||
        expected_source_set_seen) {
        if (verify_actor_source_set_only == verify_actor_headers_only ||
            !expected_source_set_seen ||
            path == nullptr || target_seen || profile_seen || library_profile_seen ||
            allocator_provider_seen || rt_check_only || rt_entry_seen || rt_report_seen ||
            constraint_descriptors_only || tree_shake || !tree_shake_roots.empty() ||
            isolate_entry_seen || tenant_execution_seen ||
            experimental_owned_int || experimental_rt_scalar_loop) {
            std::cerr << "actor source-set verification requires only trusted SHA, manifest path and verification-only mode\n";
            return 2;
        }
        try {
            const auto verified = oreslang::frontend::load_verified_actor_source_set(
                path, expected_source_set_sha);
            const auto& receipt = verified.receipt();
            if (verify_actor_headers_only) {
                const auto headers = oreslang::frontend::verify_actor_declared_headers_only(
                    verified);
                std::cout << "ACTOR_SOURCE_HEADERS_ONLY"
                          << " units=" << receipt.unit_count
                          << " namespace=" << headers.name_space
                          << " actor=" << headers.actor
                          << " contract=" << headers.contract
                          << " field=" << headers.state_field
                          << " NO_BODY_TYPECHECK_NO_IR_NO_GUEST\n";
            } else {
                std::cout << "ACTOR_SOURCE_SET_INTEGRITY_ONLY"
                          << " units=" << receipt.unit_count
                          << " namespace=" << receipt.name_space
                          << " actor=" << receipt.actor
                          << " NO_AST_NO_IR_NO_GUEST\n";
            }
            return 0;
        } catch (const std::exception& error) {
            print_safe_diagnostic(std::cerr, error.what(), 512);
            std::cerr << '\n';
            return 1;
        }
    }
    if (gpu_g1_kernel_ir && gpu_g1_other_option) {
        std::cerr << "GPU-G1-SOURCE-004: isolated G1 source lowering forbids unrelated compiler options\n";
        return 2;
    }
    // Public library architecture has exactly two layers. For now the native
    // backend only certifies the freestanding core profile on targets whose ABI
    // is explicitly no-OS, and the std profile on the ordinary hosted target.
    // This is intentionally fail-closed until effect/capability closure can
    // prove additional combinations.
    const bool freestanding_library_target = wasm32_target || cortex_m_target;
    if (!library_profile.has_value()) {
        library_profile =
            oreslang::frontend::default_library_profile(freestanding_library_target);
    }
    const std::string_view library_profile_error =
        oreslang::frontend::library_profile_admission_error(
            *library_profile, freestanding_library_target);
    if (!library_profile_error.empty()) {
        std::cerr << library_profile_error;
        if (*library_profile == oreslang::frontend::LibraryProfile::Core) {
            std::cerr << " (wasm32-unknown-unknown or thumbv7m-none-eabi)";
        }
        std::cerr << "\n";
        return 2;
    }
    if (bounded_allocator_provider && !freestanding_library_target) {
        std::cerr << "bounded-arena allocator provider is certified only for freestanding targets\n";
        return 2;
    }
    if (bounded_allocator_provider &&
            *library_profile != oreslang::frontend::LibraryProfile::Core) {
        std::cerr << "allocator provider requires library-profile=core\n";
        return 2;
    }
    const std::uint32_t admitted_provider_bits =
        bounded_allocator_provider
            ? oreslang::frontend::core_provider_bit(
                oreslang::frontend::CoreProviderRequirement::Allocator)
            : 0u;

    // Explicit experimental XDP IR is a development artifact only. It does not
    // certify verifier acceptance or authorize kernel attachment.
    const bool ebpf_xdp_target = deployment_profile == "ebpf-xdp" && experimental_ebpf_xdp_ir &&
        !target_seen && !experimental_owned_int && !experimental_rt_scalar_loop &&
        !experimental_pointer_int_aot && !experimental_static_ffi_i64 && !tree_shake &&
        !native_hard_rt_profile && !rt_check_only && !rt_entry_seen && !rt_report_seen &&
        !analyze_only && !frontend_check_only && !emit_scalar_effect_ir &&
        !constraint_descriptors_only && !isolate_entry_seen && !source_log_manifest_seen &&
        !allocator_provider_seen && !tenant_vm_guest && !freestanding;
    if (experimental_ebpf_xdp_ir && !ebpf_xdp_target) {
        std::cerr << "experimental eBPF XDP IR requires only --deployment-profile=ebpf-xdp (no --target or runtime experiments)\n";
        return 2;
    }
    if (!deployment_profile.empty() && !ebpf_xdp_target) {
        try {
            oreslang::DeploymentProfile::parse(deployment_profile).require_certified_emitter();
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 2;
        }
    }
    if (emit_scalar_effect_ir &&
            (analyze_only || frontend_check_only || constraint_descriptors_only ||
             tree_shake || !tree_shake_roots.empty() || experimental_owned_int ||
             experimental_rt_scalar_loop || native_hard_rt_profile || rt_check_only ||
             rt_entry_seen || rt_report_seen || target_seen || isolate_entry_seen ||
             source_log_manifest_seen || allocator_provider_seen)) {
        std::cerr << "scalar effect-IR export requires default host target and no other profile\n";
        return 2;
    }
    if (analyze_only &&
            (constraint_descriptors_only || rt_check_only || rt_entry_seen ||
             rt_report_seen || native_hard_rt_profile || experimental_owned_int ||
             experimental_rt_scalar_loop || tree_shake || !tree_shake_roots.empty() ||
             target_seen || bounded_allocator_provider || allocator_provider_seen)) {
        std::cerr << "--analyze is a host no-codegen source-admission mode; cannot combine with codegen, RT or target flags\n";
        return 2;
    }
    if ((sealed_scalar_aot || sealed_class_fields_aot || actor_region_v1_aot) &&
        (wasm32_target || cortex_m_target || experimental_owned_int ||
         experimental_rt_scalar_loop || native_hard_rt_profile || rt_check_only ||
         rt_entry_seen || rt_report_seen || tree_shake ||
         !tree_shake_roots.empty() || isolate_entry_seen ||
         bounded_allocator_provider || constraint_descriptors_only)) {
        std::cerr << "sealed scalar AOT only supports isolated host scalar codegen\n";
        return 2;
    }
    // The MCP modes describe the ordinary hosted build. Reject every other
    // option, including ones added later, rather than describe another build.
    if (mcp_descriptors_only || mcp_embed_descriptors) {
        const bool other_mode = std::any_of(argv + 1, argv + argc, [&](const char* raw) {
            const std::string_view option(raw);
            return option.rfind("--", 0) == 0 && option != "--no-core-log" &&
                option.rfind("--core-log-level=", 0) != 0 &&
                option != (mcp_descriptors_only ? "--mcp-descriptors" : "--mcp-embed-descriptors");
        });
        if (other_mode) {
            std::cerr << (mcp_descriptors_only
                ? "mcp-descriptors is metadata-only and cannot be combined with codegen options\n"
                : "mcp-embed-descriptors requires ordinary host LLVM codegen\n");
            return 2;
        }
    }
    if (constraint_descriptors_only &&
            (tree_shake || !tree_shake_roots.empty() || native_hard_rt_profile ||
             rt_check_only || rt_entry_seen || rt_report_seen ||
             experimental_owned_int || experimental_rt_scalar_loop || experimental_pointer_int_aot ||
             experimental_static_ffi_i64 || static_ffi_i64_capability ||
             target_seen || allocator_provider_seen || tenant_execution_seen)) {
        std::cerr << "constraint-descriptors is a metadata-only mode and cannot be combined with execution/codegen options\n";
        return 2;
    }
    if (isolate_entry_seen && (tree_shake || !tree_shake_roots.empty() ||
            wasm32_target || cortex_m_target || experimental_owned_int ||
            experimental_rt_scalar_loop || native_hard_rt_profile ||
            bounded_allocator_provider || rt_check_only || rt_report_seen)) {
        std::cerr << "isolate entry supports only ordinary host scalar codegen\n";
        return 2;
    }
    if (source_log_manifest_seen &&
        (wasm32_target || cortex_m_target || native_hard_rt_profile ||
         rt_report_seen || rt_check_only || tree_shake || isolate_entry_seen ||
         constraint_descriptors_only || bounded_allocator_provider ||
         experimental_rt_scalar_loop)) {
        std::cerr << "checked source-log IDs currently require unoptimized hosted scalar LLVM AOT\n";
        return 2;
    }
    if (!tree_shake && !tree_shake_roots.empty()) {
        std::cerr << "tree-shake-root requires --tree-shake\n";
        return 2;
    }
    if (rt_entry_seen && !native_hard_rt_profile && !rt_report_seen) {
        std::cerr << "rt-entry requires --rt-check, --profile=native-hard-rt, or --rt-report\n";
        return 2;
    }
    oreslang::CoreLog::Level admittedLevel = oreslang::CoreLog::Level::Off;
    if (!oreslang::CoreLog::parse_level(coreLogLevel, admittedLevel)) {
        std::cerr << "invalid core log level (off|error|warn|info|debug|trace)\n";
        return 2;
    }
    // Default/off does not allocate or initialize 8192 recorder slots.
    // Optional diagnostics must not make ordinary compilation fail on OOM.
    std::unique_ptr<oreslang::CoreLog> coreLog;
    if (admittedLevel != oreslang::CoreLog::Level::Off)
        coreLog.reset(new (std::nothrow) oreslang::CoreLog(admittedLevel));
    if (path == nullptr) {
        std::cerr << "usage: oreslang-llvmc [--jit] [--bounded-guest-recursion] [--experimental-ebpf-xdp-ir] [--emit-scalar-effect-ir] [--guest-abi=tenant-vm|atto-wasm-actor-v1] [--experimental-pointer-int-aot] [--experimental-nominal-enum-v1] [--experimental-static-ffi-i64-aot] [--ffi-grant=atto.math.i64.v1] [--release|--strict-aot|--hard-rt] [--freestanding] [--deployment-profile=ebpf-xdp|ebpf-tc|carrier-linux|fpga-hls|asic-rtl (not yet certified)] [--allocator-provider=bounded-arena] [--library-profile=core|std] [--constraint-descriptors] [--mcp-descriptors] [--mcp-embed-descriptors] [--aot-profile=sealed-scalar-v1|sealed-class-fields-v1|actor-region-v1] [--tree-shake] [--tree-shake-root=name ...] [--profile=native-hard-rt] [--check|--analyze] [--rt-check] [--rt-entry=name/arity] [--rt-report=path] [--target=host|wasm32|wasm32-unknown-unknown|thumbv7m-none-eabi|x86_64-unknown-linux-gnu|aarch64-unknown-linux-gnu|i686-unknown-linux-gnu|armv7-unknown-linux-gnueabihf] [--experimental-owned-int] [--experimental-rt-scalar-loop] [--isolate-entry=name --tenant-execution=trusted|untrusted] [--core-log-level=off|error|warn|info|debug|trace] [--no-core-log] <source.atto|source.ores>\n"
                  << "Supported: int functions/parameters, return arithmetic, and same-module calls.\n";
        return 2;
    }
    std::string source_module;
    std::string source_namespace;
    try {
        std::cout.exceptions(std::ios::badbit | std::ios::failbit);
        const std::size_t kMaxSourceBytes = ebpf_xdp_target ? 16u * 1024u :
            (cortex_m_target ? 128u * 1024u : 8u * 1024u * 1024u);
        const char* source_overflow = ebpf_xdp_target
            ? "eBPF XDP source exceeds 16 KiB admission limit" : cortex_m_target
            ? "cortex-m source exceeds 128 KiB limit"
            : "native source exceeds 8 MiB admission limit";
        const SourceIdentity expected_source_identity =
            capture_source_identity(path, kMaxSourceBytes, source_overflow);
        SourceIdentity source_identity;
        const auto text = read_regular_source(
            path, kMaxSourceBytes, source_overflow,
            &source_identity, &expected_source_identity);
        require_valid_source_utf8(text);
        // A closed direct-ABI module has no imports, top-level execution,
        // effects, main, or hidden parameters. Do not bypass other modes:
        // permit the already admitted hosted std default to be explicit.
        // An allocator provider or freestanding ABI cannot enter this path.
        if (oreslang::has_direct_pair_formal(text)) {
            bool supported_host=false;
#if defined(__linux__) && defined(__x86_64__) && defined(__LP64__) && defined(__GLIBC__)
            supported_host=true;
#endif
            for (int i=1; i<argc; ++i) {
                const std::string_view option(argv[i]);
                if (argv[i]!=path && option!="--check" && option!="--library-profile=std" &&
                    option!="--target=host" &&
                    option!="--target=x86_64-unknown-linux-gnu")
                    throw std::runtime_error("E_BYVAL_PROFILE: incompatible compiler option");
            }
            if (!frontend_check_only && hosted_linux_triple.empty() && !supported_host)
                throw std::runtime_error("E_BYVAL_TARGET: unsupported host ABI");
            const auto module=oreslang::emit_direct_pair_module(text);
            if (!frontend_check_only) std::cout << module;
            return 0;
        }
        // Independently identity-check and bound the on-disk manifest. A
        // source-controlled JSON file does not become trusted runtime input
        // merely by matching the .atto filename: the compiler revalidates
        // every exact guest routine/site against the native parsed Program.
        std::optional<oreslang::CheckedSourceLogManifestV1> checked_source_logs;
        if (source_log_manifest_seen) {
            // Source identity is keyed by a physical package-relative path,
            // not a user-supplied alias or symlink spelling that could assign
            // two immutable IDs to the same on-disk callable.
            oreslang::telemetry::require_exact_source_log_paths(
                std::filesystem::current_path(), path, source_log_manifest_path);
            if (paths_alias(path, source_log_manifest_path))
                throw std::runtime_error("source-log manifest must not alias source");
            const auto* manifest_file = source_log_manifest_path.c_str();
            constexpr std::size_t manifest_limit = 131072u;
            const auto immutable_manifest = capture_source_identity(
                manifest_file, manifest_limit,
                "checked source-log manifest exceeds 128 KiB");
            SourceIdentity read_manifest{};
            const auto manifest_text = read_regular_source(
                manifest_file, manifest_limit,
                "checked source-log manifest exceeds 128 KiB",
                &read_manifest, &immutable_manifest);
            checked_source_logs = oreslang::parse_checked_source_log_manifest_v1(
                manifest_text, std::string_view(path));
        }
        // Target/capability directives are lexical comments in the native
        // subset. Reject rather than silently discard unverified portability
        // constraints before parsing or emitting LLVM IR.
        if (text.find("// ores:") != std::string::npos) {
            throw std::runtime_error("native target admission unsupported: ores environment headers require compiler verification");
        }
        if (gpu_g1_kernel_ir) {
            // Isolated compiler-backed kernel-only proof; NOT general gpu fnc,
            // host launch, device execution or a host-target scalar function.
            const std::string source_path(path);
            if (source_path.size() < 6 ||
                source_path.compare(source_path.size() - 5, 5, ".atto") != 0)
                throw std::runtime_error("GPU-G1-SOURCE-001: canonical .atto extension required");
            if (text.size() > 65536)
                throw std::runtime_error("GPU-G1-SOURCE-001: source exceeds kernel budget");
            const auto kernel = oreslang::gpu::g1::compile_g1_saxpy_source(text);
            std::cout << kernel.llvm_ir;
            std::cout.flush();
            return 0;
        }
        if (experimental_rt_scalar_loop && (wasm32_target || experimental_owned_int))
            throw std::runtime_error("scalar-loop frame requires native host and no owned-int experiment");
        if (cortex_m_target && text.size() > 128u * 1024u)
            throw std::runtime_error("cortex-m source exceeds 128 KiB limit");
        if (native_hard_rt_profile && (wasm32_target || cortex_m_target))
            throw std::runtime_error("native-hard-rt profile currently requires the host target");
        if (native_hard_rt_profile && experimental_owned_int)
            throw std::runtime_error("native-hard-rt profile rejects experimental owned heap lowering");

        if (experimental_static_ffi_i64) {
            // Test-only static native C i64 ABI; never implies actor FFI, imported
            // modules, signed supervisor authorization or production permissions.
            if (!experimental_static_ffi_i64 || !static_ffi_i64_capability ||
                    experimental_pointer_int_aot || wasm32_target || cortex_m_target ||
                    tenant_vm_guest || experimental_owned_int ||
                    experimental_rt_scalar_loop || bounded_allocator_provider ||
                    tree_shake || !tree_shake_roots.empty() || native_hard_rt_profile ||
                    rt_check_only || rt_entry_seen || rt_report_seen ||
                    constraint_descriptors_only) {
                throw std::runtime_error(
                    "static FFI i64 AOT proof requires explicit grant and isolated --target=host");
            }
            const auto ir = oreslang::static_ffi_i64_aot::compile(text);
            std::cout << ir;
            std::cout.flush();
            return 0;
        }

        if (experimental_pointer_int_aot) {
            // Pointer M2a now enters the same canonical native lexer,
            // typed Program HIR, shared ownership checker and LLVM emitter.
            // Its admitted grammar remains a closed-world nonescaping stack
            // specialization until full Pointer<T> lowering is verified.
            if (static_ffi_i64_capability ||
                    wasm32_target || cortex_m_target || tenant_vm_guest ||
                    experimental_owned_int || experimental_rt_scalar_loop ||
                    bounded_allocator_provider || tree_shake ||
                    !tree_shake_roots.empty() || native_hard_rt_profile ||
                    rt_check_only || rt_entry_seen || rt_report_seen ||
                    constraint_descriptors_only) {
                throw std::runtime_error(
                    "Pointer<int> AOT M1 requires isolated --target=host "
                    "without ownership, scheduler, RT, FFI grant, tree shaking or allocator overrides");
            }
            // Normal native frontend Program -> ownership checker -> LLVM
            // emission, not the M1 standalone source-to-IR shortcut.
            auto ast = oreslang::parse_program(text, false, false, true);
            const auto ir = oreslang::emit_verified_llvm_ir(ast);
            std::cout << ir;
            std::cout.flush();
            return 0;
        }

        // A normal source unit may receive exactly one compiler-approved native
        // C i64 symbol through its semantic FFI gate. This temporary CLI grant
        // is NOT a signed supervisor capability or a foreign-actor permission.
        if (static_ffi_i64_capability &&
                (wasm32_target || cortex_m_target || tenant_vm_guest ||
                 native_hard_rt_profile || rt_check_only || rt_entry_seen ||
                 rt_report_seen || tree_shake || !tree_shake_roots.empty() ||
                 experimental_owned_int || experimental_rt_scalar_loop ||
                 experimental_pointer_int_aot || bounded_allocator_provider))
            throw std::runtime_error(
                "normal static FFI i64 requires host AOT with isolated approved linker grant");
        if (emit_protocol_actors) {
            const auto program = oreslang::parse_verified_protocol_actor_library(text, language_version);
            std::cout << oreslang::protocol_actor_codegen::emit(program);
            return 0;
        }

        // Keep nominal source confined to this explicit compiler-owned
        // lowering lane. The original file was read and authenticated above;
        // the synthetic scalar text is never accepted as guest source and
        // cannot introduce imports, external enum parameters, or raw tags.
        if (experimental_nominal_enum_v1 &&
                (experimental_owned_int || experimental_rt_scalar_loop ||
                 wasm32_target || cortex_m_target || native_hard_rt_profile ||
                 rt_check_only || rt_report_seen || constraint_descriptors_only ||
                 tree_shake || !tree_shake_roots.empty() ||
                 isolate_entry_seen || bounded_allocator_provider ||
                 library_profile_seen))
            throw std::runtime_error(
                "ADT v1 nominal enum lowering supports only isolated host-native source");
        const std::string admitted_text = experimental_nominal_enum_v1
            ? oreslang::frontend::lower_nominal_enum_v1(text) : text;
        auto ast = oreslang::load_native_program(
            path, admitted_text, source_identity, experimental_owned_int,
            experimental_rt_scalar_loop, !wasm32_target && !cortex_m_target,
            admitted_provider_bits, static_ffi_i64_capability, language_version,
            stable_local_scalar_modules);
        source_module = ast.module;
        source_namespace = ast.namespace_name;
        if (ast.counter_plan &&
            (tree_shake || native_hard_rt_profile || rt_check_only || rt_report_seen ||
             constraint_descriptors_only || analyze_only || sealed_scalar_aot || sealed_class_fields_aot ||
             actor_region_v1_aot || actor_region_v1_guest || actor_region_v2_guest || isolate_entry_seen ||
             tenant_execution_seen || bounded_allocator_provider || source_log_manifest_seen ||
             build_profile == BuildProfile::StrictAot || !hosted_linux_triple.empty()))
            throw std::runtime_error("counter program requires ordinary hosted AOT");
        // Refuse a non-derivable actor upgrade before any artifact exists.
        namespace upgrade = atto::actor_state_manifest_v1;
        const auto actor_states =
            actor_upgrade ? upgrade::describe(ast.actors) : upgrade::Manifest{};
        if (actor_upgrade && actor_states.empty())
            throw std::runtime_error("actor upgrade options need a program that defines an actor");
        if (!upgrade_from_path.empty())
            upgrade::require_upgradable(
                upgrade::parse(read_regular_source(upgrade_from_path.c_str(), upgrade::kMaxBytes,
                                                   "previous actor state manifest exceeds 1 MiB")),
                actor_states);
        std::string actor_abi_text, actor_interface_text;
        if (actor_interface) {
            namespace interface = atto::actor_interface_v1;
            const auto& actor = interface::require_describable(ast.actors);
            actor_abi_text = interface::render_abi(actor);
            actor_interface_text = interface::render_interface(actor);
        }
        if (ast.protocol_guest) {
            if (wasm32_target || cortex_m_target || tenant_vm_guest || freestanding ||
                experimental_owned_int || experimental_rt_scalar_loop || static_ffi_i64_capability ||
                native_hard_rt_profile || rt_check_only || rt_report_seen || rt_entry_seen ||
                tree_shake || !tree_shake_roots.empty() || constraint_descriptors_only ||
                allocator_provider_seen || library_profile_seen || actor_region_v1_guest ||
                actor_region_v2_guest || sealed_scalar_aot || sealed_class_fields_aot ||
                actor_region_v1_aot || isolate_entry_seen || source_log_manifest_seen)
                throw std::runtime_error("E_PROTOCOL_GUEST: verified protocol main requires the host profile");
            if (!frontend_check_only) std::cout << oreslang::protocol_actor_codegen::emit(ast);
            return 0;
        }
        // A lexical scalar loop has valid native CFG continuation semantics,
        // but no static WCET / termination proof or actor scheduler yield.
        // Preserve strict target admission for hard-RT and freestanding ABIs.
        if (native_hard_rt_profile || rt_report_seen || cortex_m_target || wasm32_target) {
            std::function<bool(const oreslang::Statement&)> has_unbounded_loop =
                [&](const oreslang::Statement& stmt) {
                    return stmt.kind == oreslang::Statement::Kind::Loop
                        || std::any_of(stmt.then_statements.begin(),
                            stmt.then_statements.end(), has_unbounded_loop)
                        || std::any_of(stmt.else_statements.begin(),
                            stmt.else_statements.end(), has_unbounded_loop);
                };
            for (const auto& fn : ast.functions)
                if (std::any_of(fn.statements.begin(), fn.statements.end(),
                        has_unbounded_loop))
                    throw std::runtime_error(
                        "native scalar loop requires WCET/termination and cooperative"
                        " scheduler proof for hard-RT, freestanding or wasm targets");
        }


        if (owner_backed_inverted_abi && !ast.inverted_main)
            throw std::runtime_error("--owner-backed-inverted-abi requires an admitted inverted main");
        if (ast.inverted_main) {
            if (!hosted_linux_triple.empty())
                throw std::runtime_error("inverted i64 slice cross target is not qualified");
            // Bounded production two-i64 stack owner only; no escaping
            // handles, async/actor lifetime or cross-target RT guarantees.
            // wasm32 lowers the SAME parser-verified MIR and owner close,
            // but exports the full signed i64 through main:()->i64.
            // No fallback interpreter, native heap, or actor ABI is added.
            if (experimental_owned_int || experimental_rt_scalar_loop ||
                    cortex_m_target || native_hard_rt_profile ||
                    rt_check_only || rt_report_seen || rt_entry_seen ||
                    tree_shake || !tree_shake_roots.empty() ||
                    constraint_descriptors_only || library_profile_seen ||
                    allocator_provider_seen || actor_upgrade)
                throw std::runtime_error(
                    "production inverted i64 slice requires plain host or wasm32 compilation without extra owner, RT or profile flags");
            if (owner_backed_inverted_abi && wasm32_target)
                throw std::runtime_error("owner-backed inverted ABI v1 is host-native only");
            const auto verified = oreslang::dop::mir::verify_production_inverted_i64(ast);
            const auto llvm_ir = owner_backed_inverted_abi
                ? oreslang::dop::mir::emit_owner_abi_i64_pair_ir(
                    verified.mir, verified.operands)
                : wasm32_target
                    ? oreslang::dop::mir::emit_wasm32_i64_pair_ir(
                        verified.mir, verified.operands)
                    : oreslang::dop::mir::emit_native_i64_pair_ir(
                        verified.mir, verified.operands);
            std::cout << llvm_ir;
            std::cout.flush();
            if (coreLog) coreLog->dump(stderr);
            return 0;
        }


        // Checked two-owner native AOT: both branches converge on exactly
        // two compiler-generated drops, with no interpreter or GC fallback.
        if (actor_region_v2_guest) {
            if (actor_region_v1_guest || wasm32_target || cortex_m_target ||
                tree_shake || experimental_owned_int || experimental_rt_scalar_loop ||
                native_hard_rt_profile || rt_check_only || rt_report_seen ||
                constraint_descriptors_only || bounded_allocator_provider ||
                isolate_entry_seen) {
                throw std::runtime_error(
                    "actor-region-v2 guest AOT rejects incompatible compiler profiles");
            }
            std::cout << oreslang::emit_actor_region_v2_guest_ir(ast);
            std::cout.flush();
            return 0;
        }

        // Explicitly selected, compiler-backed experimental native guest path.
        // It consumes the production parser/type/ownership-checked AST, not a
        // text rewrite, an interpreter or an independently trusted fixture.
        // Keep all ordinary LLVM/actor lowering untouched. This narrow slice
        // rejects async, exceptions, mutation, ownership escapes and other
        // unmodeled edges before emitting even one LLVM IR byte.
        if (actor_region_v1_guest) {
            if (wasm32_target || cortex_m_target || tree_shake ||
                experimental_owned_int || experimental_rt_scalar_loop ||
                native_hard_rt_profile || rt_check_only || rt_report_seen ||
                constraint_descriptors_only || bounded_allocator_provider ||
                isolate_entry_seen) {
                throw std::runtime_error(
                    "actor-region-v1 guest AOT rejects incompatible compiler profiles");
            }
            std::cout << oreslang::emit_actor_region_v1_guest_ir(ast);
            std::cout.flush();
            return 0;
        }

        // Strict admission happens on the fully resolved and ownership-checked
        // Program, before any executable LLVM IR or sidecar is emitted.
        if (sealed_scalar_aot) require_sealed_scalar_aot_graph(ast);
        if (sealed_class_fields_aot) require_sealed_scalar_aot_graph(ast, true);
        if (actor_region_v1_aot) require_actor_region_v1_aot_graph(ast);

        if (ast.native_continuation &&
                (tree_shake || native_hard_rt_profile || rt_check_only || rt_report_seen ||
                 constraint_descriptors_only))
            throw std::runtime_error("native channel continuation ABI requires ordinary hosted AOT");

        if (frontend_check_only) {
            // Source decoding, import admission and supported-subset parsing
            // succeeded. No LLVM IR, executable, or runtime is emitted.
            // This is NOT type/effect inference or full backend lowering.
            if (coreLog) coreLog->dump(stderr);
            return 0;
        }

        // A enabled telemetry scope currently calls CLOCK_MONOTONIC on a
        // native carrier. It has not been subjected to a proven WCET/time
        // budget; do not certify this as hard-real-time compatible merely
        // because the compiler can emit native LLVM IR.
        if (native_hard_rt_profile || rt_report_seen) {
            std::function<bool(const oreslang::Statement&)> has_span =
                [&](const oreslang::Statement& stmt) {
                    return stmt.kind ==
                            oreslang::Statement::Kind::UsingTelemetrySpan
                        || std::any_of(stmt.then_statements.begin(),
                            stmt.then_statements.end(), has_span)
                        || std::any_of(stmt.else_statements.begin(),
                            stmt.else_statements.end(), has_span);
                };
            for (const auto& fn : ast.functions)
                if (std::any_of(fn.statements.begin(),
                        fn.statements.end(), has_span))
                    throw std::runtime_error(
                        "native telemetry using lacks bounded WCET/probe"
                        " budget proof for native-hard-rt profile");
        }

        if (analyze_only) {
            // This is after the real parser, linker and type/ownership gates.
            // Never emit IR or execute guest code in the analysis path.
            return print_native_analysis_v0(ast);
        }

        if (ebpf_xdp_target) {
            std::cout << oreslang::emit_experimental_ebpf_xdp_ir(ast);
            std::cout.flush();
            if (coreLog) coreLog->dump(stderr);
            return 0;
        }

        if (emit_scalar_effect_ir) {
            // Validate the same AST with the ordinary backend before exposing
            // the conservative scalar effect model.
            (void)oreslang::emit_verified_llvm_ir(ast, false, false);
            std::cout << oreslang::emit_native_scalar_effect_ir_v1(ast);
            std::cout.flush();
            return 0;
        }

        if (mcp_descriptors_only) {
            // Fail closed: an AST accepted by the loader may still be rejected
            // by LLVM's verified lowering (e.g. reserved ABI symbols).
            // A descriptor must never advertise a program the backend cannot
            // compile. This mode does not execute or link the guest.
            const std::string verified_ir = oreslang::emit_verified_llvm_ir(
                ast, false, false, false);
            (void)verified_ir;
            std::cout << oreslang::runtime::mcp_m1::emit_json(ast);
            std::cout.flush();
            return 0;
        }

        if (constraint_descriptors_only) {
            for (const auto& descriptor : ast.type_constraint_descriptors) {
                std::cout << "descriptor\t"
                          << descriptor.schema_id << '\t'
                          << descriptor.qualified_type_name << '\t'
                          << descriptor.representation << '\t'
                          << (descriptor.validation_required ? "true" : "false") << '\t'
                          << descriptor.fingerprint << '\t'
                          << descriptor.canonical << '\n';
            }
            std::cout.flush();
            return 0;
        }

        if (rt_report_seen && path != nullptr && paths_alias(path, rt_report_path))
            throw std::runtime_error("rt-report path must not overwrite source input");

        if (native_hard_rt_profile || rt_report_seen) {
            const auto report = oreslang::analyze_native_hard_rt(ast, rt_entry);
            const std::string report_json = report.to_json();
            if (rt_report_seen) {
                std::ofstream output(rt_report_path, std::ios::out | std::ios::trunc);
                if (!output) throw std::runtime_error("cannot open rt-report output");
                output.exceptions(std::ios::badbit | std::ios::failbit);
                output << report_json;
                output.flush();
            }
            if (rt_check_only) {
                std::cout << report_json;
                std::cout.flush();
                if (coreLog) coreLog->dump(stderr);
                return report.source_admitted ? 0 : 1;
            }
            if (native_hard_rt_profile && !report.source_admitted) {
                throw std::runtime_error(
                    "native-hard-rt admission failed [" + report.diagnostic +
                    "]: " + report.reason);
            }
        }

        if (android_aarch64_target) {
            // Pilot surface: import-free int functions without a main. Actors,
            // classes, heap ownership, suspension and effects stay rejected.
            if (experimental_owned_int || experimental_rt_scalar_loop ||
                !ast.module.empty() || !ast.classes.empty() || !ast.actors.empty() ||
                !ast.sum_types.empty() || !ast.generators.empty() ||
                !ast.cooperative_loops.empty() || ast.functions.empty())
                throw std::runtime_error("android aarch64 target supports only import-free scalar functions");
            constexpr std::size_t max_functions = 32;
            constexpr std::size_t max_parameters = 8;
            constexpr std::size_t max_expression_nodes = 4096;
            constexpr std::size_t max_expression_depth = 32;
            if (ast.functions.size() > max_functions)
                throw std::runtime_error("android aarch64 function count exceeds 32");
            std::size_t expression_nodes = 0;
            std::function<bool(const oreslang::Expression&, std::size_t)> scalar =
                [&](const oreslang::Expression& expr, std::size_t depth) -> bool {
                if (depth > max_expression_depth || ++expression_nodes > max_expression_nodes)
                    throw std::runtime_error("android aarch64 scalar expression budget exceeded");
                using Kind = oreslang::Expression::Kind;
                switch (expr.kind) {
                    case Kind::Integer: case Kind::Variable: return true;
                    case Kind::Negate: return expr.left && scalar(*expr.left, depth + 1);
                    case Kind::Add: case Kind::Subtract: case Kind::Multiply:
                        return expr.left && expr.right &&
                               scalar(*expr.left, depth + 1) && scalar(*expr.right, depth + 1);
                    default: return false;
                }
            };
            for (const auto& fn : ast.functions) {
                if (fn.name == "main" || fn.returns_void || !fn.result ||
                    !fn.locals.empty() || !fn.statements.empty() ||
                    !fn.early_returns.empty() || !fn.actor_spawns.empty() ||
                    !fn.actor_sends.empty() || !fn.actor_stops.empty() ||
                    !fn.actor_actions.empty() || !fn.actor_field_writes.empty() ||
                    fn.scalar_while || fn.caught_throw_value ||
                    !fn.caught_throw_defers.empty() || fn.has_declared_effects)
                    throw std::runtime_error("android aarch64 target rejects main, effects or non-scalar functions");
                if (fn.parameters.size() > max_parameters)
                    throw std::runtime_error("android aarch64 parameter budget exceeded");
                for (const auto& param : fn.parameters)
                    if (!param.class_name.empty() || !param.sum_type.empty() || !param.generic_type.empty() ||
                        param.scalar_type != oreslang::ScalarType::I64 ||
                        param.mode != oreslang::Parameter::Mode::Value)
                        throw std::runtime_error("android aarch64 target requires value int parameters");
                if (!scalar(*fn.result, 0))
                    throw std::runtime_error("android aarch64 target requires bounded scalar expressions");
            }
        }

        if (cortex_m_target) {
            // Deliberately small freestanding ABI: i64 scalar functions only.
            // Never lower native actors, heap regions or unverified host calls
            // merely because they happen to compile into some LLVM IR.
            if (experimental_owned_int || experimental_rt_scalar_loop ||
                !ast.module.empty() || !ast.classes.empty() ||
                !ast.cooperative_loops.empty() || ast.functions.empty())
                throw std::runtime_error("cortex-m target supports only freestanding scalar functions");
            constexpr std::size_t max_functions = 64;
            constexpr std::size_t max_parameters = 8;
            constexpr std::size_t max_expression_nodes = 4096;
            constexpr std::size_t max_expression_depth = 32;
            constexpr std::size_t max_call_depth = 16;
            if (ast.functions.size() > max_functions)
                throw std::runtime_error("cortex-m function count exceeds 64");
            std::size_t expression_nodes = 0;
            std::unordered_map<std::string, std::vector<std::string>> edges;
            std::function<bool(const oreslang::Expression&, std::size_t,
                               std::vector<std::string>&)> scalar =
                [&](const oreslang::Expression& expr, std::size_t depth,
                    std::vector<std::string>& calls) -> bool {
                if (depth > max_expression_depth || ++expression_nodes > max_expression_nodes)
                    throw std::runtime_error("cortex-m expression budget exceeded");

                using Kind = oreslang::Expression::Kind;
                switch (expr.kind) {
                    case Kind::Integer: case Kind::Boolean:
                    case Kind::Variable: return true;
                    case Kind::Negate: case Kind::Abs: case Kind::LogicalNot:
                        return expr.left && scalar(*expr.left, depth + 1, calls);
                    case Kind::Add: case Kind::Subtract: case Kind::Multiply:
                    case Kind::Equal: case Kind::NotEqual:
                    case Kind::Less: case Kind::LessEqual:
                    case Kind::Greater: case Kind::GreaterEqual:
                    case Kind::LogicalAnd: case Kind::LogicalOr:
                    case Kind::LogicalXor: case Kind::BitXor:
                        return expr.left && expr.right &&
                               scalar(*expr.left, depth + 1, calls) &&
                               scalar(*expr.right, depth + 1, calls);
                    case Kind::Call:
                        if (expr.arguments.size() > max_parameters) return false;
                        calls.push_back(expr.name);
                        for (const auto& arg : expr.arguments)
                            if (!arg || !scalar(*arg, depth + 1, calls)) return false;
                        return true;
                    case Kind::ArrayCall:
                        if (!bounded_allocator_provider || !expr.left ||
                                expr.left->kind != Kind::Variable ||
                                expr.name != "get" ||
                                expr.arguments.size() != 1 ||
                                !expr.arguments.front())
                            return false;
                        return scalar(
                            *expr.arguments.front(), depth + 1, calls);
                    case Kind::Field:
                        return bounded_allocator_provider && expr.left &&
                            expr.left->kind == Kind::Variable &&
                            expr.name == "size";
                    default: return false;
                }
            };
            if (!ast.actors.empty()) {
                if (ast.actors.size() > 8 || ast.functions.size() != 1 ||
                    ast.functions.front().name != "main")
                    throw std::runtime_error("cortex-m actors require 1..8 actor types and only main");
                const auto& start = ast.functions.front();
                if (start.returns_void || !start.result ||
                    start.result->kind != oreslang::Expression::Kind::Integer ||
                    !start.locals.empty() || !start.statements.empty() ||
                    !start.early_returns.empty() || start.has_declared_effects ||
                    start.actor_spawns.empty() || start.actor_spawns.size() > 8 ||
                    start.actor_sends.size() > 32 ||
                    start.actor_stops.size() != start.actor_spawns.size() ||
                    !start.parameters.empty())
                    throw std::runtime_error("cortex-m actor bootstrap requires bounded source main");
                if (start.actor_actions.size() !=
                        start.actor_sends.size() + start.actor_stops.size())
                    throw std::runtime_error("cortex-m actor action plan inconsistent");
                for (const auto& actor : ast.actors) {
                    if (actor.fields.empty() || actor.fields.size() > 8 ||
                        actor.on_message.actor_field_writes.size() > 16 ||
                        !actor.on_message.result)
                        throw std::runtime_error("cortex-m actor field or handler budget exceeded");
                    for (const auto& field : actor.fields) {
                        if (!field.initializer ||
                            field.initializer->kind != oreslang::Expression::Kind::Integer)
                            throw std::runtime_error("cortex-m actors need literal i64 field initialization");
                    }
                    std::vector<std::string> calls;
                    if (!scalar(*actor.on_message.result, 0, calls) || !calls.empty())
                        throw std::runtime_error("cortex-m actor return must be scalar without guest calls");
                    for (const auto& write : actor.on_message.actor_field_writes) {
                        calls.clear();
                        if (!write.expression || !scalar(*write.expression, 0, calls) ||
                            !calls.empty())
                            throw std::runtime_error("cortex-m actor writes must be scalar without guest calls");
                    }
                }
                for (const auto& send : start.actor_sends) {
                    if (!send.payload ||
                        send.payload->kind != oreslang::Expression::Kind::Integer)
                        throw std::runtime_error("cortex-m actor send must be a literal i64");
                }
                // All bootstrap effects are statically ordered. Prove no
                // mailbox can overflow before lowering irreversible void sends.
                // The runtime's 16-entry cap is an ABI contract, not a hint.
                std::unordered_map<std::string, std::size_t> pending;
                std::unordered_set<std::string> stopped;
                for (const auto& spawn : start.actor_spawns) {
                    if (!pending.emplace(spawn.name, 0).second)
                        throw std::runtime_error("cortex-m duplicate actor ref");
                }
                for (const auto& action : start.actor_actions) {
                    std::string ref;
                    if (action.kind == oreslang::ActorAction::Kind::Send) {
                        if (action.index >= start.actor_sends.size())
                            throw std::runtime_error("cortex-m invalid actor send index");
                        ref = start.actor_sends[action.index].reference;
                    } else {
                        if (action.index >= start.actor_stops.size())
                            throw std::runtime_error("cortex-m invalid actor stop index");
                        ref = start.actor_stops[action.index];
                    }
                    const auto it = pending.find(ref);
                    if (it == pending.end() || stopped.count(ref))
                        throw std::runtime_error("cortex-m invalid or stopped actor capability");
                    if (action.kind == oreslang::ActorAction::Kind::Send) {
                        if (++it->second > 16)
                            throw std::runtime_error("cortex-m static mailbox capacity exceeded (16)");
                    } else {
                        stopped.insert(ref);
                    }
                }
                if (stopped.size() != pending.size())
                    throw std::runtime_error("cortex-m bootstrap must stop all actors");
                // The trusted C runtime owns static actors, mailboxes, and
                // orderly stop/drain; this does not admit guest awaits.
            }
            auto guarded_scalar_returns = [&](const oreslang::Function& fn) {
                if (fn.statements.size() > 8) return false;
                for (const auto& statement : fn.statements) {
                    if (statement.kind != oreslang::Statement::Kind::Conditional ||
                            !statement.condition ||
                            statement.condition_lhs || statement.condition_rhs ||
                            !statement.else_statements.empty() ||
                            statement.then_statements.size() != 1)
                        return false;
                    const auto& terminal = statement.then_statements.front();
                    if (terminal.kind != oreslang::Statement::Kind::Return ||
                            !terminal.expression ||
                            terminal.condition || terminal.condition_lhs ||
                            terminal.condition_rhs ||
                            !terminal.then_statements.empty() ||
                            !terminal.else_statements.empty())
                        return false;
                    std::vector<std::string> condition_calls;
                    if (!scalar(*statement.condition, 0, condition_calls) ||
                            !condition_calls.empty())
                        return false;
                    std::vector<std::string> return_calls;
                    if (!scalar(*terminal.expression, 0, return_calls))
                        return false;
                }
                return true;
            };
            auto bounded_allocator_function =
                [&](const oreslang::Function& fn) {
                    if (!bounded_allocator_provider ||
                            fn.locals.empty() || fn.locals.size() > 20 ||
                            !fn.statements.empty())
                        return false;
                    std::unordered_set<std::string> arrays;
                    std::size_t owners = 0;
                    std::size_t effects = 0;
                    for (const auto& local : fn.locals) {
                        if (local.int_array) {
                            if (++owners > 4 || !local.owner_mutable ||
                                    local.heap_owned || local.new_class ||
                                    !local.class_name.empty() ||
                                    local.initializer)
                                return false;
                            if (!arrays.insert(local.name).second)
                                return false;
                            continue;
                        }
                        if (local.name.rfind("$effect", 0) != 0 ||
                                !local.initializer ||
                                local.initializer->kind !=
                                    oreslang::Expression::Kind::ArrayCall ||
                                ++effects > 16)
                            return false;
                        const auto& call = *local.initializer;
                        if (!call.left ||
                                call.left->kind !=
                                    oreslang::Expression::Kind::Variable ||
                                !arrays.count(call.left->name))
                            return false;
                        const bool clear = call.name == "clear";
                        const std::size_t expected =
                            (call.name == "add" || call.name == "reserve") ? 1 :
                            (call.name == "set" ? 2 : 0);
                        if ((!clear && expected == 0) ||
                                call.arguments.size() != expected)
                            return false;
                        for (const auto& argument : call.arguments) {
                            std::vector<std::string> calls;
                            if (!argument ||
                                    !scalar(*argument, 0, calls) ||
                                    !calls.empty())
                                return false;
                        }
                    }
                    return owners != 0;
                };
            for (const auto& fn : ast.functions) {
                const bool scalar_function =
                    fn.locals.empty() && guarded_scalar_returns(fn);
                const bool allocator_function =
                    bounded_allocator_function(fn);
                if ((!ast.actors.empty() && fn.name != "main") ||
                    (ast.actors.empty() && fn.name == "main") ||
                    fn.returns_void || !fn.result ||
                    (!scalar_function && !allocator_function) ||
                    !fn.early_returns.empty() ||
                    (ast.actors.empty() && (!fn.actor_spawns.empty() ||
                        !fn.actor_sends.empty() || !fn.actor_stops.empty() ||
                        !fn.actor_actions.empty() || !fn.actor_field_writes.empty())) ||
                    fn.scalar_while || fn.caught_throw_value ||
                    !fn.caught_throw_defers.empty() || fn.has_declared_effects)
                    throw std::runtime_error(
                        "cortex-m target rejects main, effects or unbounded functions");
                if (fn.parameters.size() > max_parameters)
                    throw std::runtime_error("cortex-m parameter budget exceeded");
                for (const auto& param : fn.parameters)
                    if (!param.class_name.empty() ||
                        param.mode != oreslang::Parameter::Mode::Value)
                        throw std::runtime_error("cortex-m target requires value int parameters");
                std::vector<std::string> calls;
                if (!scalar(*fn.result, 0, calls))
                    throw std::runtime_error("cortex-m target requires bounded scalar expressions");
                if (!edges.emplace(fn.name, std::move(calls)).second)
                    throw std::runtime_error("cortex-m target rejects overloaded function names");
            }
            // Source-level cycles are forbidden on tiny stacks. The call-graph
            // path limit caps nesting even when individual ASTs are shallow.
            std::unordered_set<std::string> active;
            std::unordered_map<std::string, std::size_t> longest;
            std::function<std::size_t(const std::string&)> walk =
                [&](const std::string& name) -> std::size_t {
                const auto known = longest.find(name);
                if (known != longest.end()) return known->second;
                if (!active.insert(name).second)
                    throw std::runtime_error("cortex-m recursive call graph rejected");
                auto node = edges.find(name);
                if (node == edges.end())
                    throw std::runtime_error("cortex-m unresolved function call");
                std::size_t depth = 1;
                for (const auto& dependency : node->second) {
                    const auto child = walk(dependency);
                    if (child >= max_call_depth)
                        throw std::runtime_error("cortex-m call depth budget exceeded");
                    depth = std::max(depth, child + 1);
                }
                active.erase(name);
                longest.emplace(name, depth);
                return depth;
            };
            for (const auto& fn : ast.functions) (void)walk(fn.name);
        }
        // Opt-in: refuse recursion the bounded frame profile cannot prove, then
        // let the backend stop a call chain deeper than 64 with exit status 75.
        if (bounded_guest_recursion) {
            if (wasm32_target || cortex_m_target || tenant_vm_guest || !ast.actors.empty())
                throw std::runtime_error("--bounded-guest-recursion requires an actor-free host program");
            (void)oreslang::require_native_guest_call_graph_bounded(ast, true);
            ast.bounded_guest_recursion = true;
        }

        if (tree_shake) {
            // Tree shaking is an optimization, not conditional compilation.
            // Validate/codegen the complete admitted source once before pruning
            // so unsupported target features cannot hide in unreachable code.
            (void)oreslang::emit_verified_llvm_ir(
                ast, wasm32_target, cortex_m_target,
                bounded_allocator_provider, {}, actor_region_v1_aot, {}, {},
                tenant_vm_guest, hosted_linux_triple.empty() ? nullptr : hosted_linux_triple.c_str(), atto_scalar_actor_abi);

            // The shipped destructive pass remains function-only. For class
            // programs, retain every declaration rather than deleting any
            // constructor/field-initializer helper before Phase-2 graph proof.
            // Actor and continuation surfaces still fail closed.
            require_supported_tree_shake_surface(ast);
            tree_shake_functions(ast, tree_shake_roots);
        }
        // Compiler-generated, public-only descriptor from the admitted AST.
        // No client-provided metadata, runtime reflection or guest invocation.
        const auto mcp_payload = mcp_embed_descriptors
            ? oreslang::runtime::mcp_m1::emit_json(ast) : std::string();
        const auto llvm_ir = oreslang::emit_verified_llvm_ir(
                ast, wasm32_target, cortex_m_target,
                bounded_allocator_provider, isolate_entry, actor_region_v1_aot,
                checked_source_logs ? checked_source_logs->routines
                                    : std::vector<oreslang::CheckedSourceRoutineV1>{},
                checked_source_logs ? checked_source_logs->sites
                                    : std::vector<oreslang::CheckedLogSiteV1>{},
                tenant_vm_guest, hosted_linux_triple.empty() ? nullptr : hosted_linux_triple.c_str(), atto_scalar_actor_abi,
                false, mcp_payload);
        const auto write_actor_file = [&](const std::string& target, const std::string& what,
                                          const std::string& text) {
            if (target.empty()) return;
            if (paths_alias(path, target))
                throw std::runtime_error(what + " must not overwrite source input");
            std::ofstream output(target, std::ios::binary | std::ios::trunc);
            if (!output) throw std::runtime_error("cannot open " + what + " output");
            output.exceptions(std::ios::badbit | std::ios::failbit);
            output << text;
            output.close();
        };
        write_actor_file(actor_state_manifest_path, "actor state manifest",
                         upgrade::render(actor_states));
        write_actor_file(actor_abi_path, "actor ABI file", actor_abi_text);
        write_actor_file(actor_interface_path, "actor interface file", actor_interface_text);
        std::cout << llvm_ir;
        std::cout.flush();
        if (coreLog) coreLog->dump(stderr);
        return 0;
    } catch (const std::exception& error) {
        // No guest payload, exception message or source path enters CoreLog.
        if (coreLog)
            coreLog->record(oreslang::CoreLog::Level::Error,
                            oreslang::CoreLog::EventId::CompileFailed, 1);
        std::cerr << "oreslang-llvmc: ";
        std::string diagnostic = error.what();
        // Both source paths and the new manifest path may contain private CI
        // workspace metadata. Redact the full manifest path first, including
        // errors from the regular-file/identity-bound admission reader.
        const auto redact = [&](std::string_view secret, std::string_view replacement) {
            if (secret.empty()) return;
            std::size_t found = 0;
            const std::string substitute(replacement);
            while ((found = diagnostic.find(secret, found)) != std::string::npos) {
                diagnostic.replace(found, secret.size(), substitute);
                found += substitute.size();
            }
        };
        if (source_log_manifest_seen)
            redact(source_log_manifest_path, "<source-log-manifest>");
        redact(upgrade_from_path, "<previous-manifest>");
        redact(actor_state_manifest_path, "<actor-state-manifest>");
        redact(actor_abi_path, "<actor-abi>");
        redact(actor_interface_path, "<actor-interface>");
        if (path != nullptr)
            redact(path, "<source>");
        print_safe_diagnostic(std::cerr, diagnostic, 2048);
        if (path != nullptr) {
            std::string_view source_name(path);
            const auto slash = source_name.find_last_of("/\\");
            if (slash != std::string_view::npos) source_name.remove_prefix(slash + 1);
            std::cerr << " [file: ";
            print_safe_diagnostic(std::cerr, source_name, 128);
            std::cerr << "]";
        }
        if (!source_module.empty()) {
            std::cerr << " [module: ";
            print_safe_diagnostic(std::cerr, source_module, 128);
            std::cerr << "]";
        }
        if (!source_namespace.empty()) {
            std::cerr << " [namespace: ";
            print_safe_diagnostic(std::cerr, source_namespace, 128);
            std::cerr << "]";
        }
        std::cerr << '\n';
        if (coreLog) coreLog->dump(stderr);
        return 1;
    }
}

// --jit runs the ordinary compile with its output captured, then executes that
// IR in process. The driver has many emission paths; capturing them all means
// none can print IR and report success without executing the program.
static int jit_command(int argc, char** argv) {
    std::vector<char*> forwarded;
    bool seen = false;
    for (int i = 0; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (i && arg == "--jit") {
            if (seen) { std::cerr << "duplicate JIT option\n"; return 2; }
            seen = true;
            continue;
        }
        if (i && !arg.empty() && arg[0] == '-' && arg != "--tree-shake" &&
                arg.rfind("--tree-shake-root=", 0) != 0 && arg != "--target=host" &&
                arg.rfind("--core-log-level=", 0) != 0 && arg != "--no-core-log") {
            std::cerr << "ORC JIT requires a trusted host program without other compiler modes\n";
            return 2;
        }
        forwarded.push_back(argv[i]);
    }
    const int count = static_cast<int>(forwarded.size());
    forwarded.push_back(nullptr);
    std::ostringstream captured;
    int status = 0;
    {
        struct Redirect {
            std::streambuf* previous;
            explicit Redirect(std::streambuf* target) : previous(std::cout.rdbuf(target)) {}
            ~Redirect() { std::cout.rdbuf(previous); }
        } redirect(captured.rdbuf());
        status = compile_command(count, forwarded.data());
    }
    if (status != 0) return status;
    try {
        return oreslang::execute_host_llvm_ir_with_orc(captured.str());
    } catch (const std::exception& error) {
        std::cerr << "oreslang-llvmc: " << error.what() << '\n';
        return 1;
    }
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i)
        if (std::string_view(argv[i]) == "--jit") return jit_command(argc, argv);
    return compile_command(argc, argv);
}
