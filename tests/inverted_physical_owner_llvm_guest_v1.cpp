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

InvertedStructDecl declaration() {
    InvertedStructDecl d;
    d.name = "OwnerGuestRow";
    d.fields = {{"id", InvertedScalarKind::I64, true, 0}};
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
        auto* symbol = dlsym(module, "atto_owner_guest_roundtrip");
        if (!symbol) {
            const char* detail = dlerror();
            const std::string error = detail ? detail : "missing guest symbol";
            dlclose(module);
            throw std::runtime_error("dlsym failed: " + error);
        }
        auto guest = reinterpret_cast<GuestFn>(symbol);

        auto& runtime = mir::inverted_physical_owner_runtime_v1();
        const auto domain = runtime.activate_new_domain();
        auto owner = std::make_shared<Owner>(
            hir::Layout::from_decl(declaration()), 1, physical_v1::LayoutKind::aos);
        require(owner->append_zeroed_row() == 0, "owner row initialization failed");
        const auto generation = owner->generation();
        const auto handle = owner->owner_id();

        {
            Runtime::ExecutionScope scope(runtime, domain);
            require(runtime.register_owner(owner) == handle, "owner registration mismatch");
            // Taking the address forces the inline C ABI entrypoint to be
            // emitted into the host executable's dynamic symbol table.
            using AcquireWrite = decltype(&atto_inverted_owner_acquire_write_v1);
            AcquireWrite volatile acquire_write_entry = &atto_inverted_owner_acquire_write_v1;
            using ReleaseLease = decltype(&atto_inverted_owner_release_v1);
            ReleaseLease volatile release_lease_entry = &atto_inverted_owner_release_v1;
            (void)acquire_write_entry;
            (void)release_lease_entry;
            const auto guest_result = guest(handle, generation);
            require(guest_result == 42, "LLVM guest failed to write/read owner-backed cell");

            std::uint64_t token = 0, width = 0, extent = 0, actual_generation = 0;
            const void* cell = nullptr;
            const auto status = atto_inverted_owner_acquire_read_v1(
                handle, 0, "id", generation, &token, &cell, &width, &extent,
                &actual_generation);
            require(status == static_cast<std::int32_t>(Status::Ok),
                    "host read-back lease acquisition failed");
            require(cell != nullptr && width == sizeof(std::int64_t) &&
                    extent >= width && actual_generation == generation,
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
        std::cout << "OWNER_BACKED_LLVM_GUEST_PASS value=42 owner=" << handle
                  << " generation=" << generation << "\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "OWNER_BACKED_LLVM_GUEST_FAIL: " << e.what() << "\n";
        return 1;
    }
}
