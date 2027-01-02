#pragma once
// `atto deploy` for tenants: an operator changes the guest program of running tenants, as they change actors.
//
//   TenantDeploy deploy(host);
//   deploy.listen({.service = "shop"}, why);          // atto-deploy finds it with --service shop
//   deploy.offer("checkout", built_in, why);          // one program that tenants run
//   deploy.open("checkout", spec);                    // instead of host.open. The module in `spec` is filled in.
//   while (running) deploy.poll(100);                 // on a thread of the host that runs nothing else
//
// The socket, the protocol, the store and the canary rules are those of AttoDeployControlV1, and each program is one
// cohort there. Its members are tenants, because a tenant switches as a whole: TenantVmHost::upgrade.
//
// Which tenants try a version follows from the version and the tenant's name. So it is the same in every process, and a
// tenant that is opened while a version has traffic starts on the code that it would have been switched to.
//
// A tenant with a long turn can keep its old code for a while. Then the deploy goes on without waiting for it, poll() tries
// again, and until it has switched, no step of a canary passes and nothing can be promoted.
#include "oreslang/runtime/TenantVm.hpp"
#include "oreslang/runtime/TenantVmGuestLoader.hpp"

#include <memory>
#include <string>

namespace oreslang::runtime::vm {

// Either a socket or a service. AttoDeployControlV1.h says what they may be, and who can connect.
struct DeployOptions {
    std::string socket;
    std::string service;
    std::string store; // a directory for promoted versions. Without it, the next process starts on the built-in ones.
    std::string build; // with a store: names the build of this process, such as its commit
};

class TenantDeploy {
public:
    explicit TenantDeploy(TenantVmHost& host); // the host must outlive this
    ~TenantDeploy();                           // removes the socket. The tenants go on.
    TenantDeploy(const TenantDeploy&) = delete;
    TenantDeploy& operator=(const TenantDeploy&) = delete;

    // `why` says for a person why something was refused.
    Status listen(const DeployOptions& options, std::string& why);
    // Before its first tenant. At most 64 programs. The name has up to 63 letters, digits, '.', '_' and '-'. With a store
    // its tenants start on the version that was promoted last. If that cannot be used, they start on `built_in`, the
    // status is Ok all the same, and `why` is not empty.
    Status offer(const std::string& name, LoadedGuest built_in, std::string& why);
    // Do not upgrade such a tenant by other means.
    VmOpenResult open(const std::string& name, VmSpec spec);

    // Answers a request if one comes in that time, and goes on with what is under way. 1: a client was there. 0: none.
    // -1: the socket failed. A tenant with long turns can hold it up for two seconds.
    int poll(int timeout_ms);
    // With a store: this process is healthy, so its promoted versions may be used at the next start as well. After three
    // starts without this, the built-in ones are used.
    bool started();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oreslang::runtime::vm
