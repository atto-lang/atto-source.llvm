// Host-only ISO-002 interoperability test. Compile with -Isrc/main/cpp and
// -I<atto-common-source>/contracts/actor-placement-v1 (host_admission.h).
#include "host_admission.h"
#include "oreslang/runtime/ActorSlabHeap.hpp"
#include <cassert>
#include <cstring>
#ifdef NDEBUG
#error "Admission checks require assertions"
#endif
using namespace oreslang::runtime;
int main() {
    ActorSlabHeapConfig config;
    config.reserve_bytes = config.budget_bytes = 1 << 20;
    config.commit_granule = 65536;
    ActorSlabHeap direct(config), hosted(config);
    assert(direct.ok() && hosted.ok());
    const atto_actor_v1 a{1, 1}, b{2, 1};
    const atto_binding_v1 local{ATTO_DIRECT_V1, 0, {0, 0}, {1, 1}};
    const atto_binding_v1 remote{ATTO_HOSTED_V1, 0, {8, 1}, {2, 1}};
    const atto_host_grant_v1 ga{a, local, 100, 1, 1}, gb{b, remote, 100, 1, 1};
    atto_host_domain_v1 domain{remote.tenant, 1};
    assert(atto_host_allows_v1(&ga, nullptr, a, local, 1));
    assert(atto_host_allows_v1(&gb, &domain, b, remote, 1));
    auto x = direct.allocate(8), y = hosted.allocate(8);
    assert(x && y && x.value.storage() == y.value.storage());
    auto left = direct.resolve(x.value, 8), right = hosted.resolve(y.value, 8);
    assert(left && right && left.value != right.value);
    std::memset(left.value, 17, 8);
    std::memset(right.value, 42, 8);
    // Co-resident actors share a tenant incarnation, never an actor grant or heap.
    ActorSlabHeap sibling(config);
    assert(sibling.ok());
    const atto_actor_v1 c{3, 1};
    const atto_binding_v1 peer{ATTO_HOSTED_V1, 0, remote.tenant, {3, 1}};
    atto_host_grant_v1 gc{c, peer, 100, 1, 1};
    assert(atto_host_allows_v1(&gc, &domain, c, peer, 2));
    assert(!atto_host_allows_v1(&gb, &domain, c, remote, 2));
    assert(!atto_host_allows_v1(&gc, &domain, c, remote, 2));
    auto z = sibling.allocate(8);
    assert(z && z.value.storage() == y.value.storage());
    auto third = sibling.resolve(z.value, 8);
    assert(third && third.value != right.value && third.value != left.value);
    std::memset(third.value, 73, 8);
    gc.live = 0;
    sibling.retire();
    assert(!sibling.resolve(z.value, 8));
    assert(!atto_host_allows_v1(&gc, &domain, c, peer, 2));
    assert(atto_host_allows_v1(&gb, &domain, b, remote, 2));
    auto still_live = hosted.resolve(y.value, 8);
    assert(still_live && *static_cast<unsigned char*>(still_live.value) == 42);
    assert(!atto_host_allows_v1(&gb, &domain, a, remote, 2));
    assert(!atto_host_allows_v1(&ga, nullptr, b, local, 2));
    domain.live = 0;
    assert(!atto_host_allows_v1(&gb, &domain, b, remote, 3));
    hosted.retire();
    assert(!hosted.resolve(y.value, 8));
    // Reusing the tenant slot must never revive the old grant.
    ++domain.identity.generation;
    domain.live = 1;
    assert(!atto_host_allows_v1(&gb, &domain, b, remote, 4));
    auto rebound = remote;
    rebound.tenant = domain.identity;
    assert(!atto_host_allows_v1(&gb, &domain, b, rebound, 4));
    ++rebound.admission.generation;
    const atto_actor_v1 restarted{b.slot, b.generation + 1};
    const atto_host_grant_v1 fresh{restarted, rebound, 100, 1, 1};
    assert(!atto_host_allows_v1(&fresh, &domain, b, rebound, 4));
    assert(atto_host_allows_v1(&fresh, &domain, restarted, rebound, 4));
    assert(atto_host_allows_v1(&ga, nullptr, a, local, 5));
    auto survivor = direct.resolve(x.value, 8);
    assert(survivor && *static_cast<unsigned char*>(survivor.value) == 17);
}
