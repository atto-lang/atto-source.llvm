#pragma once
// Keeps the other hardware thread of a core away from a carrier.
//
// Two hardware threads of one core share its caches and predictors, so what runs on one can measure the other. With core
// scheduling (Linux 5.14, CONFIG_SCHED_CORE) the kernel runs two threads on one core at the same time only if they have the
// same cookie. Each carrier gets a cookie of its own. So nothing runs beside a guest: no other tenant, no thread of the
// embedding program and no other process. The price is that the other hardware thread idles meanwhile.
//
// It does nothing about tenants that run after one another on one carrier. And in a virtual machine the kernel only knows the
// processors that it was given. What else runs on the real core is up to the hypervisor.
#include "oreslang/runtime/TenantVm.hpp"

#include <cerrno>
#if defined(__linux__)
#include <cstdio>
#include <sys/prctl.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#endif

namespace oreslang::runtime::vm::internal {

#if defined(__linux__)
constexpr int kPrSchedCore = 62; // linux/prctl.h, which may be older than the kernel
constexpr unsigned long kSchedCoreGet = 0, kSchedCoreCreate = 1, kScopeThread = 0;
#endif

// Whether this machine shows no core with two hardware threads. A virtual machine may not say that it has them.
inline bool no_sibling_threads() noexcept {
#if defined(__linux__)
    std::FILE* file = std::fopen("/sys/devices/system/cpu/smt/active", "re");
    if (!file) return false;
    const int active = std::fgetc(file);
    std::fclose(file);
    return active == '0';
#elif defined(__APPLE__)
    int logical = 0, physical = 0;
    std::size_t size = sizeof logical;
    if (sysctlbyname("hw.logicalcpu_max", &logical, &size, nullptr, 0) != 0) return false;
    size = sizeof physical;
    if (sysctlbyname("hw.physicalcpu_max", &physical, &size, nullptr, 0) != 0) return false;
    return physical > 0 && logical == physical;
#else
    return false;
#endif
}

// Gives the calling thread a cookie that no other thread has.
inline CoreScheduling schedule_this_thread_alone() noexcept {
#if defined(__linux__)
    if (prctl(kPrSchedCore, kSchedCoreCreate, 0UL, kScopeThread, 0UL) == 0) {
        unsigned long long cookie = 0; // believe the kernel, not the return value
        if (prctl(kPrSchedCore, kSchedCoreGet, 0UL, kScopeThread, &cookie) == 0 && cookie != 0) return CoreScheduling::Active;
        return CoreScheduling::Unavailable;
    }
    if (errno == ENODEV) return CoreScheduling::NotNeeded; // the kernel knows of no core with two threads
#endif
    return no_sibling_threads() ? CoreScheduling::NotNeeded : CoreScheduling::Unavailable;
}

} // namespace oreslang::runtime::vm::internal
