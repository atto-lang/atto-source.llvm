#define ORESLANG_NATIVE_GRANT_TESTING 1
#include "oreslang/runtime/NativeRegionRegistry.hpp"
namespace oreslang::runtime {
struct NativeRegionRegistryTestAccess {
    static std::uint64_t reserve_id(oreslang::MonotonicDomainV1& ids) {
        return NativeRegionRegistry::reserve_registry_id(ids);
    }
    static NativeRegionRegistry::Grant issue(NativeRegionRegistry& registry,
        NativeRegionRegistry::Trust trust, ActorHeapIdentity owner,
        std::uint64_t region, std::uint64_t allocation, void* base,
        std::size_t bytes, TrustedPointerWindow::Mode mode) {
        return registry.issue(trust, owner, region, allocation, base, bytes, mode);
    }
    static void fence_actor(NativeRegionRegistry& registry, ActorHeapIdentity owner) {
        registry.fence_actor(owner);
    }
};
}

#include <array>
#include <atomic>
#include <thread>
#include <cstdint>
#include <stdexcept>
using namespace oreslang::runtime;
template<class F> void reject(F f) {
    bool caught = false;
    try { f(); } catch (const std::logic_error&) { caught = true; }
    if (!caught) throw std::runtime_error("expected grant denial");
}
// Same allocator and failure path used by the actual registry constructor.
// Independent local counters avoid weakening the global identity invariant.
static void registry_identity_exhaustion() {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    oreslang::MonotonicDomainV1 ids(max - 3);
    std::array<std::atomic<unsigned>, 2> issued{};
    std::atomic<unsigned> denied{0}, unexpected{0};
    std::atomic<bool> start{false};
    std::array<std::thread, 8> workers;
    for (auto& worker : workers) worker = std::thread([&] {
        while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
        try {
            const auto id = NativeRegionRegistryTestAccess::reserve_id(ids);
            if (id == max - 2) ++issued[0];
            else if (id == max - 1) ++issued[1];
            else ++unexpected;
        } catch (const std::overflow_error&) {
            ++denied;
        } catch (...) {
            ++unexpected;
        }
    });
    start.store(true, std::memory_order_release);
    for (auto& worker : workers) worker.join();
    if (issued[0] != 1 || issued[1] != 1 || denied != 6 || unexpected != 0)
        throw std::runtime_error("registry identity exhaustion race violated");
    for (unsigned i = 0; i < 64; ++i) {
        bool rejected = false;
        try { (void)NativeRegionRegistryTestAccess::reserve_id(ids); }
        catch (const std::overflow_error&) { rejected = true; }
        if (!rejected) throw std::runtime_error("exhausted identity reused");
    }
    oreslang::MonotonicDomainV1 normal;
    if (NativeRegionRegistryTestAccess::reserve_id(normal) != 1 ||
        NativeRegionRegistryTestAccess::reserve_id(normal) != 2)
        throw std::runtime_error("normal identity sequence changed");
}
int main() {
    registry_identity_exhaustion();
    NativeRegionRegistry registry;
    // Only this test build can call the private issuance hook. Production guest
    // code cannot request a trusted grant by passing Trust::Trusted.
    auto issue = [&](NativeRegionRegistry::Trust trust, ActorHeapIdentity actor,
                     std::uint64_t region, std::uint64_t allocation, void* base,
                     std::size_t bytes, TrustedPointerWindow::Mode mode) {
        return NativeRegionRegistryTestAccess::issue(registry, trust, actor,
            region, allocation, base, bytes, mode);
    };
    const ActorHeapIdentity owner{1, 2, 3}, other{1, 4, 3}, stale{1, 2, 2};
    // The native allocation-domain ABI permits actor ID zero. Only runtime
    // and incarnation epoch zero are invalid provenance.
    const ActorHeapIdentity actorZero{1, 0, 7};
    const ActorHeapIdentity invalidRuntime{0, 1, 7};
    const ActorHeapIdentity invalidEpoch{1, 1, 0};
    std::uint32_t actorZeroBacking = 77;
    {
        // Keep independent fixture setup separate from the identity census below.
        NativeRegionRegistry zeroRegistry;
        const auto zeroGrant = NativeRegionRegistryTestAccess::issue(zeroRegistry,
            NativeRegionRegistry::Trust::Trusted, actorZero, 4, 1,
            &actorZeroBacking, sizeof(actorZeroBacking),
            TrustedPointerWindow::Mode::ReadOnly);
        if (zeroRegistry.at<std::uint32_t>(zeroGrant, actorZero).load(actorZero) != 77)
            throw std::runtime_error("valid actor zero grant rejected");
        NativeRegionRegistryTestAccess::fence_actor(zeroRegistry, actorZero);
        reject([&] { (void)zeroRegistry.at<std::uint32_t>(zeroGrant, actorZero); });
    }
    for (const ActorHeapIdentity bad : {invalidRuntime, invalidEpoch}) {
        bool rejectedInvalid = false;
        try {
            (void)issue(NativeRegionRegistry::Trust::Trusted,
                bad, 5, 1, &actorZeroBacking, sizeof(actorZeroBacking),
                TrustedPointerWindow::Mode::ReadOnly);
        } catch (const std::invalid_argument&) { rejectedInvalid = true; }
        if (!rejectedInvalid) throw std::runtime_error("invalid domain admitted");
    }

    std::array<std::uint32_t, 4> bytes{{10, 20, 30, 40}};
    reject([&] { issue(NativeRegionRegistry::Trust::Untrusted, owner, 9, 1,
        bytes.data(), sizeof(bytes), TrustedPointerWindow::Mode::ReadWrite); });
    // Invalid enum values must never silently turn into ordinary RAM access.
    bool invalid_mode_rejected = false;
    try {
        (void)issue(NativeRegionRegistry::Trust::Trusted, owner, 9, 1,
            bytes.data(), sizeof(bytes), static_cast<TrustedPointerWindow::Mode>(255));
    } catch (const std::invalid_argument&) {
        invalid_mode_rejected = true;
    }
    if (!invalid_mode_rejected) throw std::runtime_error("invalid mode admitted");
    reject([&] { (void)issue(static_cast<NativeRegionRegistry::Trust>(255),
        owner, 9, 1, bytes.data(), sizeof(bytes),
        TrustedPointerWindow::Mode::ReadWrite); });
    auto grant = issue(NativeRegionRegistry::Trust::Trusted, owner, 9, 1,
        bytes.data(), sizeof(bytes), TrustedPointerWindow::Mode::ReadWrite);
    // Even distinct actor identities cannot obtain aliased grants over the
    // same backing bytes. Read-only aliasing also requires explicit sharing.
    reject([&] { (void)issue(NativeRegionRegistry::Trust::Trusted,
        other, 11, 4, bytes.data(), sizeof(bytes),
        TrustedPointerWindow::Mode::ReadOnly); });
    reject([&] { (void)issue(NativeRegionRegistry::Trust::Trusted,
        owner, 12, 5, bytes.data() + 1, sizeof(std::uint32_t),
        TrustedPointerWindow::Mode::ReadWrite); });
    // Disjoint adjacent windows are permitted and must not be mistaken for
    // overlapping ranges.
    std::array<std::uint32_t, 2> adjacentBacking{{55, 66}};
    auto adjacentLeft = issue(NativeRegionRegistry::Trust::Trusted,
        owner, 13, 6, adjacentBacking.data(), sizeof(std::uint32_t),
        TrustedPointerWindow::Mode::ReadOnly);
    auto adjacentRight = issue(NativeRegionRegistry::Trust::Trusted,
        other, 14, 7, adjacentBacking.data() + 1, sizeof(std::uint32_t),
        TrustedPointerWindow::Mode::ReadOnly);
    if (registry.at<std::uint32_t>(adjacentRight, other).load(other) != 66)
        throw std::runtime_error("adjacent window not readable");
    registry.revoke(adjacentRight);
    registry.revoke(adjacentLeft);
    // Independent registry instances must not accept grants that coincidentally
    // share slot, generation, region, allocation and actor identifiers.
    NativeRegionRegistry foreignRegistry;
    std::array<std::uint32_t, 4> foreignBytes{{10, 20, 30, 40}};
    auto foreignGrant = NativeRegionRegistryTestAccess::issue(foreignRegistry,
        NativeRegionRegistry::Trust::Trusted, owner, 9, 1,
        foreignBytes.data(), sizeof(foreignBytes),
        TrustedPointerWindow::Mode::ReadOnly);
    if (foreignGrant.slot != grant.slot ||
        foreignGrant.provenance != grant.provenance ||
        foreignGrant.registry_id == grant.registry_id)
        throw std::runtime_error("cross-registry replay fixture invalid");
    reject([&] { (void)foreignRegistry.at<std::uint32_t>(grant, owner); });
    reject([&] { (void)registry.at<std::uint32_t>(foreignGrant, owner); });
    reject([&] { foreignRegistry.revoke(grant); });
    foreignRegistry.revoke(foreignGrant);
    auto p = registry.at<std::uint32_t>(grant, owner);
    if (p.offset(owner, 2).load(owner) != 30) throw std::runtime_error("bad pointer");
    reject([&] { (void)registry.at<std::uint32_t>(grant, other); });
    reject([&] { (void)registry.at<std::uint32_t>(grant, stale); });
    auto forged = grant;
    ++forged.provenance.generation;
    reject([&] { (void)registry.at<std::uint32_t>(forged, owner); });
    reject([&] { registry.revoke(forged); });
    registry.revoke(grant);
    reject([&] { (void)p.load(owner); });
    reject([&] { (void)registry.at<std::uint32_t>(grant, owner); });
    reject([&] { registry.revoke(grant); });
    auto second = issue(NativeRegionRegistry::Trust::Trusted, owner, 9, 1,
        bytes.data(), sizeof(bytes), TrustedPointerWindow::Mode::ReadOnly);
    if (second.slot == grant.slot || second.provenance.generation == grant.provenance.generation)
        throw std::runtime_error("grant identity reused");
    registry.revoke(second);

    // Self-revocation must not release the allocation while an FFI callback
    // still holds its raw T*. The callback may request revocation, but the
    // caller must retry after the active foreign scope has unwound.
    auto ffiGrant = issue(NativeRegionRegistry::Trust::Trusted, owner, 9, 1,
        bytes.data(), sizeof(bytes), TrustedPointerWindow::Mode::ReadWrite);
    auto ffiPointer = registry.at<std::uint32_t>(ffiGrant, owner);
    const int callbackResult = ffiPointer.with_ffi_address(owner, [&](std::uint32_t* raw) {
        reject([&] { registry.revoke(ffiGrant); });
        if (*raw != 10) throw std::runtime_error("FFI address released inside callback");
        reject([&] { (void)registry.at<std::uint32_t>(ffiGrant, other); });
        return 7;
    });
    if (callbackResult != 7) throw std::runtime_error("FFI callback not completed");
    // Deferred revocation takes effect at callback return, before the retry
    // completes the registry cleanup.
    reject([&] { (void)ffiPointer.load(owner); });
    registry.revoke(ffiGrant);
    reject([&] { registry.revoke(ffiGrant); });

    // Exercise concurrent registry lookup against revocation. Both outcomes
    // are permitted for a racing lookup, but no access may succeed after
    // revoke() has completed.
    auto racingGrant = issue(NativeRegionRegistry::Trust::Trusted, owner, 10, 2,
        bytes.data(), sizeof(bytes), TrustedPointerWindow::Mode::ReadOnly);
    auto racingPointer = registry.at<std::uint32_t>(racingGrant, owner);
    std::atomic<bool> go{false}, ready{false}, stopped{false};
    std::thread reader([&] {
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        // Establish a real successful access before initiating revocation.
        (void)registry.at<std::uint32_t>(racingGrant, owner).load(owner);
        ready.store(true, std::memory_order_release);
        while (!stopped.load(std::memory_order_acquire)) {
            try {
                (void)registry.at<std::uint32_t>(racingGrant, owner).load(owner);
                (void)racingPointer.load(owner);
            } catch (const std::logic_error&) {
                break;
            }
        }
    });
    go.store(true, std::memory_order_release);
    while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
    registry.revoke(racingGrant);
    stopped.store(true, std::memory_order_release);
    reader.join();
    reject([&] { (void)registry.at<std::uint32_t>(racingGrant, owner); });
    reject([&] { (void)racingPointer.load(owner); });
    // Trust downgrade / actor retirement must invalidate every cached cursor,
    // not just reject future lookups. Reincarnation gets a distinct epoch.
    const ActorHeapIdentity fencedActor{12, 13, 14};
    const ActorHeapIdentity nextIncarnation{12, 13, 15};
    const ActorHeapIdentity siblingActor{12, 16, 14};
    std::array<std::uint32_t, 2> fencedBacking{{101, 202}};
    std::array<std::uint32_t, 1> siblingBacking{{303}};
    const auto fencedGrant = issue(NativeRegionRegistry::Trust::Trusted,
        fencedActor, 88, 1, fencedBacking.data(), sizeof(fencedBacking),
        TrustedPointerWindow::Mode::ReadWrite);
    const auto siblingGrant = issue(NativeRegionRegistry::Trust::Trusted,
        siblingActor, 89, 1, siblingBacking.data(), sizeof(siblingBacking),
        TrustedPointerWindow::Mode::ReadOnly);
    auto stalePointer = registry.at<std::uint32_t>(fencedGrant, fencedActor);
    if (stalePointer.load(fencedActor) != 101)
        throw std::runtime_error("fence test precondition failed");
    NativeRegionRegistryTestAccess::fence_actor(registry, fencedActor);
    NativeRegionRegistryTestAccess::fence_actor(registry, fencedActor); // Idempotent retirement.
    reject([&] { (void)stalePointer.load(fencedActor); });
    reject([&] { stalePointer.store(fencedActor, 22); });
    reject([&] { (void)registry.at<std::uint32_t>(fencedGrant, fencedActor); });
    reject([&] { (void)issue(NativeRegionRegistry::Trust::Trusted,
        fencedActor, 90, 1, fencedBacking.data(), sizeof(fencedBacking),
        TrustedPointerWindow::Mode::ReadOnly); });
    if (registry.at<std::uint32_t>(siblingGrant, siblingActor).load(siblingActor) != 303)
        throw std::runtime_error("actor fence revoked an unrelated sibling");
    const auto restartedGrant = issue(NativeRegionRegistry::Trust::Trusted,
        nextIncarnation, 91, 1, fencedBacking.data(), sizeof(fencedBacking),
        TrustedPointerWindow::Mode::ReadOnly);
    if (registry.at<std::uint32_t>(restartedGrant, nextIncarnation).load(nextIncarnation) != 101)
        throw std::runtime_error("new incarnation could not obtain independent grant");
    reject([&] { (void)registry.at<std::uint32_t>(restartedGrant, fencedActor); });
    registry.revoke(restartedGrant);
    registry.revoke(siblingGrant);

    // A self-fence inside an FFI scope must not announce completed retirement
    // while the callback still holds a mutable raw address.
    const ActorHeapIdentity callbackActor{21, 22, 23};
    std::uint32_t callbackBacking = 404;
    const auto callbackGrant = issue(NativeRegionRegistry::Trust::Trusted,
        callbackActor, 92, 1, &callbackBacking, sizeof(callbackBacking),
        TrustedPointerWindow::Mode::ReadWrite);
    auto callbackPointer = registry.at<std::uint32_t>(callbackGrant, callbackActor);
    std::uint32_t secondCallbackBacking = 505;
    const auto secondCallbackGrant = issue(NativeRegionRegistry::Trust::Trusted,
        callbackActor, 94, 1, &secondCallbackBacking, sizeof(secondCallbackBacking),
        TrustedPointerWindow::Mode::ReadOnly);
    auto secondCallbackPointer = registry.at<std::uint32_t>(
        secondCallbackGrant, callbackActor);
    bool deferredFence = false;
    const auto callbackStatus = callbackPointer.with_ffi_address(callbackActor,
        [&](std::uint32_t* raw) {
            try { NativeRegionRegistryTestAccess::fence_actor(registry, callbackActor); }
            catch (const std::logic_error&) { deferredFence = true; }
            if (!deferredFence || *raw != 404)
                throw std::runtime_error("active FFI pointer was prematurely retired");
            return 7;
        });
    if (callbackStatus != 7 || !deferredFence)
        throw std::runtime_error("self-fence did not defer correctly");
    reject([&] { (void)callbackPointer.load(callbackActor); });
    // A deferred self-fence must still synchronously revoke every *other*
    // cursor belonging to that actor, not abort after the first callback.
    reject([&] { (void)secondCallbackPointer.load(callbackActor); });
    reject([&] { (void)registry.at<std::uint32_t>(callbackGrant, callbackActor); });
    reject([&] { (void)registry.at<std::uint32_t>(secondCallbackGrant, callbackActor); });
    NativeRegionRegistryTestAccess::fence_actor(registry, callbackActor); // Retire after callback quiescence.
    reject([&] { (void)issue(NativeRegionRegistry::Trust::Trusted,
        callbackActor, 93, 1, &callbackBacking, sizeof(callbackBacking),
        TrustedPointerWindow::Mode::ReadWrite); });

    // Cross-thread actor fencing must wait for all raw FFI callbacks to
    // quiesce before declaring the actor's backing storage reclaimable.
    const ActorHeapIdentity asyncActor{31, 32, 33};
    std::uint32_t asyncBacking = 606;
    const auto asyncGrant = issue(NativeRegionRegistry::Trust::Trusted,
        asyncActor, 95, 1, &asyncBacking, sizeof(asyncBacking),
        TrustedPointerWindow::Mode::ReadWrite);
    auto asyncPointer = registry.at<std::uint32_t>(asyncGrant, asyncActor);
    std::atomic<bool> ffiEntered{false}, releaseFfi{false}, fenceStarted{false},
                      fenceFinished{false};
    std::thread ffiWorker([&] {
        asyncPointer.with_ffi_address(asyncActor, [&](std::uint32_t* raw) {
            if (*raw != 606) throw std::runtime_error("bad async FFI precondition");
            ffiEntered.store(true, std::memory_order_release);
            while (!releaseFfi.load(std::memory_order_acquire))
                std::this_thread::yield();
        });
    });
    while (!ffiEntered.load(std::memory_order_acquire))
        std::this_thread::yield();
    std::thread fenceWorker([&] {
        fenceStarted.store(true, std::memory_order_release);
        NativeRegionRegistryTestAccess::fence_actor(registry, asyncActor);
        fenceFinished.store(true, std::memory_order_release);
    });
    while (!fenceStarted.load(std::memory_order_acquire))
        std::this_thread::yield();
    // FFI is deliberately still inside its callback: actor-wide revocation
    // must not report success or allow the caller to unmap memory yet.
    if (fenceFinished.load(std::memory_order_acquire))
        throw std::runtime_error("actor fence finished while raw FFI was active");
    releaseFfi.store(true, std::memory_order_release);
    ffiWorker.join();
    fenceWorker.join();
    if (!fenceFinished.load(std::memory_order_acquire))
        throw std::runtime_error("actor fence did not complete after FFI exit");
    reject([&] { (void)asyncPointer.load(asyncActor); });
    reject([&] { (void)registry.at<std::uint32_t>(asyncGrant, asyncActor); });

}
