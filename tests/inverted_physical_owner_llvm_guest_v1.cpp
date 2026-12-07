#include "oreslang/types/InvertedPhysicalOwnerLeaseAbiV1.hpp"

#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using namespace oreslang;
using namespace oreslang::dop;
using Runtime = mir::InvertedPhysicalOwnerRuntimeV1;
using Owner = mir::InvertedPhysicalOwnerV1;
using Status = mir::InvertedOwnerLeaseAbiStatusV1;
using GuestFn = std::int64_t (*)(std::uint64_t, std::uint64_t);

InvertedStructDecl legacy_declaration() {
    InvertedStructDecl d;
    d.name = "OwnerGuestRow";
    d.fields = {{"id", InvertedScalarKind::I64, true, 0}};
    return d;
}
InvertedStructDecl verified_mir_declaration() {
    InvertedStructDecl d;
    d.name = "OwnerBackedPair";
    d.fields = {
        {"left", InvertedScalarKind::I64, true, 0},
        {"right", InvertedScalarKind::I64, true, 0}
    };
    return d;
}

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::invalid_argument("usage: owner-llvm-guest <shared-module>");
        void* module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
        if (!module) throw std::runtime_error(std::string("dlopen failed: ") + dlerror());

        // Prefer the function emitted from verified production MIR. The
        // older hand-authored LLVM IR guest remains a compatibility fixture.
        dlerror();
        auto* symbol = dlsym(module, "atto_owner_backed_main");
        const char* lookup_error = dlerror();
        const bool verified_mir_guest = lookup_error == nullptr && symbol != nullptr;
        if (!verified_mir_guest) {
            dlerror();
            symbol = dlsym(module, "atto_owner_guest_roundtrip");
            lookup_error = dlerror();
        }
        if (!symbol || lookup_error) {
            const std::string error = lookup_error ? lookup_error : "missing guest symbol";
            dlclose(module);
            throw std::runtime_error("dlsym failed: " + error);
        }
        auto guest = reinterpret_cast<GuestFn>(symbol);

        auto& runtime = mir::inverted_physical_owner_runtime_v1();
        const auto domain = runtime.activate_new_domain();
        const auto layout = hir::Layout::from_decl(
            verified_mir_guest ? verified_mir_declaration() : legacy_declaration());
        auto owner = std::make_shared<Owner>(
            layout, verified_mir_guest ? 2u : 1u, physical_v1::LayoutKind::aos);
        if (!verified_mir_guest)
            require(owner->append_zeroed_row() == 0, "legacy owner row initialization failed");
        const auto generation = owner->generation();
        const auto handle = owner->owner_id();
        const char* field = verified_mir_guest ? "left" : "id";
        std::uint64_t reported_generation = generation;

        {
            Runtime::ExecutionScope scope(runtime, domain);
            require(runtime.register_owner(owner) == handle, "owner registration mismatch");
            // Retain the inline C ABI entrypoints in the host dynamic symbol
            // table so generated LLVM modules can resolve each call.
            using AppendRow = decltype(&atto_inverted_owner_append_row_v1);
            using AcquireWrite = decltype(&atto_inverted_owner_acquire_write_v1);
            using ReleaseLease = decltype(&atto_inverted_owner_release_v1);
            AppendRow volatile append_row_entry = &atto_inverted_owner_append_row_v1;
            AcquireWrite volatile acquire_write_entry = &atto_inverted_owner_acquire_write_v1;
            ReleaseLease volatile release_lease_entry = &atto_inverted_owner_release_v1;
            (void)append_row_entry;
            (void)acquire_write_entry;
            (void)release_lease_entry;

            const auto guest_result = guest(handle, generation);
            require(guest_result == 42, "LLVM guest failed to return owner-backed value");

            const auto current_generation = owner->generation();
            reported_generation = current_generation;
            std::uint64_t token = 0, width = 0, extent = 0, actual_generation = 0;
            const void* cell = nullptr;
            const auto status = atto_inverted_owner_acquire_read_v1(
                handle, 0, field, current_generation, &token, &cell, &width, &extent,
                &actual_generation);
            require(status == static_cast<std::int32_t>(Status::Ok),
                    "host same-owner read-back lease acquisition failed");
            require(cell != nullptr && width == sizeof(std::int64_t) &&
                    extent >= width && actual_generation == current_generation,
                    "host read-back metadata mismatch");
            std::int64_t read_back = 0;
            std::memcpy(&read_back, cell, sizeof(read_back));
            require(read_back == 42, "host did not observe LLVM guest's owner write");
            require(atto_inverted_owner_release_v1(token) ==
                    static_cast<std::int32_t>(Status::Ok),
                    "host read-back lease release failed");
            require(runtime.current_scope_has_no_leases(),
                    "guest or host left an ABI lease active");
        }

        require(runtime.begin_domain_retirement(domain), "domain retirement did not begin");
        require(runtime.finish_domain_retirement(domain), "quiescent domain did not retire");
        require(runtime.active_lease_count() == 0, "owner runtime retained a lease token");
        owner.reset();
        require(dlclose(module) == 0, "dlclose failed");
        std::cout << (verified_mir_guest
            ? "VERIFIED_MIR_OWNER_GUEST_PASS"
            : "OWNER_BACKED_LLVM_GUEST_PASS")
            << " value=42 owner=" << handle
            << " generation=" << owner->generation() << "\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "OWNER_BACKED_LLVM_GUEST_FAIL: " << e.what() << "\n";
        return 1;
    }
}
