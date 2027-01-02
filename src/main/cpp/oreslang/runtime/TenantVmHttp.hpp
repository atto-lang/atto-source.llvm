#pragma once
// A service that calls web servers for tenants. A tenant can reach only what its grant allows, and nothing without one.
//
// A guest that awaits `get` of std.http has the kind `atto.std.http`, and nothing to declare. Open the service for that
// kind. Another guest declares an actor of any name that receives this class, and never answers it itself:
//
//   define class HttpHeader as pub val String name; pub val String value; end
//   define class HttpCall as pub val int id; pub val String method; pub val String url;
//     pub val Array<HttpHeader> headers; pub val String body; end
//
// The actor that asked gets `HttpAnswer { id: int, outcome: Result<HttpReply, E> }` with the id of the call, where
// `HttpReply` is { status: int, headers: Array<HttpHeader>, body: String }. Every status is a reply, also 404. E can be
// String, or an enum with these cases: permission_denied, invalid_request, not_resolved, transport, tls, timeout,
// invalid_utf8, resource_limit.
//
// Nothing is repeated, redirects are not followed, and no connection is used twice. What a server's name stands for is
// looked up by the host, and checked before the host connects to just that address. Certificates are always checked.
#include "oreslang/runtime/TenantVm.hpp"
#include "oreslang/runtime/TenantVmTypes.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace oreslang::runtime::vm {

// Lists as in --allow-net: "example.com,*.example.org:443,[2001:db8::1]:80", or "*". Empty for nothing. Deny wins over allow.
// "*" and names reach only public addresses. One of this machine or of a private network has to be allowed by address as
// well, or as "localhost", in every ceiling.
struct HttpScopes {
    std::string allow, deny;
};

struct HttpGrant {
    std::array<HttpScopes, 6> ceilings; // as in FileGrant
    std::uint32_t max_open = 4;         // calls of this tenant at once. One more fails.
    std::uint32_t timeout_ms = 10'000;  // for a whole call
    std::size_t max_body_bytes = std::size_t{1} << 20; // of an answer
};

class TenantHttp {
public:
    // `lookups` names can be looked up at once, for all tenants. One tenant never gets more than one of these threads.
    // `ca_file` has the certificates to trust, in PEM. Empty for the system's. Throws ValueRefused if it cannot be read.
    TenantHttp(TenantVmHost& host, std::uint32_t lookups, const std::string& ca_file = {});
    // Ends what is under way, without an answer. Has to wait for a name that is being looked up. Before the host's own.
    ~TenantHttp();
    TenantHttp(const TenantHttp&) = delete;
    TenantHttp& operator=(const TenantHttp&) = delete;

    static bool has_tls() noexcept; // without it, every https call fails with "tls"

    // Starts a service of that kind in the VM. It ends with the VM, or with stop_actor. Calls that are under way then may
    // still reach the server, until they time out. Throws ValueRefused if the grant is not valid, or if the kind does not
    // receive what it should.
    VmSpawnResult open(const VmHandle& vm, std::uint32_t kind, std::shared_ptr<const ActorTypes> types, const HttpGrant& grant);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace oreslang::runtime::vm
