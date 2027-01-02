#pragma once
// A service that reads and writes files for tenants. A tenant can reach only what its grant allows, and nothing without one.
//
// A guest that awaits the functions of std.fs has the kind `atto.std.fs`, and nothing to declare. Open the service for that
// kind. Another guest declares an actor of any name that receives these two classes, and never answers them itself:
//
//   define class ReadText as pub val int id; pub val String path; end
//   define class WriteText as pub val int id; pub val String path; pub val String text; end
//
// The actor that asked gets `FileAnswer { id: int, outcome: Result<String, E> }` with the id of the request. Ok has the text
// that was read, or is empty after a write. Err has the name of an FsErrorKind of std.fs. E can be String, or an enum with
// these cases: not_found, permission_denied, invalid_path, not_file, invalid_utf8, resource_limit, io_error.
//
// Paths are relative to the grant's root. The kernel keeps them beneath it: no "..", no symbolic links, no other file
// systems. Files with a second hard link are refused. A write replaces the whole file or changes nothing.
//
// A text travels in one message. So besides kMaxFileBytes, it is limited by max_payload_bytes of the tenant, and by half the
// --scratch-bytes that the guest was built with.
#include "oreslang/runtime/TenantVm.hpp"
#include "oreslang/runtime/TenantVmTypes.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace oreslang::runtime::vm {

// Each is empty for nothing, "*" for everything beneath the root, or folders and files beneath it, one per line. Deny wins over allow, and
// ignores case, as some file systems do. On macOS these also find a file under other spellings of a name, so there a deny
// has to be ASCII, and refuses every path that is not.
struct FileScopes {
    std::string allow_read, allow_write, deny_read, deny_write;
};

struct FileGrant {
    std::string root; // absolute, and no symbolic link
    // Every one of these has to allow an operation, and none may deny it: what the host allows at all, what the guest was
    // built for, what this launch asks for, what the tenant may do, what the actor may do, and what it was lent.
    std::array<FileScopes, 6> ceilings;
    std::uint64_t max_written_bytes = std::uint64_t{64} << 20; // in all, so that a tenant cannot fill the disk
};

class TenantFiles {
public:
    static constexpr std::size_t kMaxFileBytes = std::size_t{1} << 20;

    // These threads do the reading and writing, for all tenants.
    TenantFiles(TenantVmHost& host, std::uint32_t threads);
    ~TenantFiles(); // waits for the request that each thread is at. Before the host's own.
    TenantFiles(const TenantFiles&) = delete;
    TenantFiles& operator=(const TenantFiles&) = delete;

    // Starts a service of that kind in the VM. It ends with the VM, or with stop_actor. It does what it is asked in the
    // order in which that came, one after the other. Throws ValueRefused if the grant is not valid, or if the kind does not
    // receive what it should.
    VmSpawnResult open(const VmHandle& vm, std::uint32_t kind, std::shared_ptr<const ActorTypes> types, const FileGrant& grant);

private:
    void work();
    TenantVmHost& host_;
    ServiceQueue queue_;
    std::vector<std::thread> threads_;
};
} // namespace oreslang::runtime::vm
