#include "oreslang/runtime/NativeActorMembershipRegistry.hpp"
#include <cassert>
#include <cstdint>
#include <iostream>
#include <optional>
#include <stdexcept>
using Registry = oreslang::runtime::NativeActorMembershipRegistry;
int main() {
    Registry r(1, 2, 2);
    auto g = r.create_group(1, 2);
    assert(r.register_actor(7, 1));
    assert(r.join(g, 7, 1));
    auto epoch = [&](std::uint64_t gen) {
        return r.with_locked_view([&](const auto& v) { return v.membership_epoch(1, 7, gen); });
    };
    auto incarnation = [&] {
        return r.with_locked_view([](const auto& v) { return v.group_incarnation(1); });
    };
    const auto e1 = epoch(1);
    const auto i1 = incarnation();
    assert(e1 && i1);
    assert(!r.join(g, 7, 1));
    assert(epoch(1) == e1);
    auto rotated = r.rotate_join(g);
    assert(incarnation() == i1 && epoch(1) == e1);
    assert(!r.join(rotated, 7, 1));
    assert(r.leave(1, 7, 1));
    assert(!epoch(1));
    assert(r.join(rotated, 7, 1));
    const auto e2 = epoch(1);
    assert(e2 && *e2 > *e1);
    assert(r.membership_count(7, 1) == 1 && r.member_count(1) == 1);
    const auto snap = r.snapshot_group(1);
    assert(snap && snap->group_incarnation == *i1);
    auto other = r.create_group(2, 1);
    assert(r.join(other, 7, 1));
    assert(r.membership_count(7, 1) == 2);
    assert(r.close_group(1));
    assert(!epoch(1) && !incarnation());
    assert(r.membership_count(7, 1) == 1);
    assert(r.contains(2, 7, 1));
    auto fresh = r.create_group(1, 2);
    assert(r.join(fresh, 7, 1));
    const auto i2 = incarnation(), e3 = epoch(1);
    assert(i2 && *i2 > *i1 && e3 && *e3 > *e2);
    assert(!r.contains_snapshot_member(*snap, {7, 1}));
    assert(!r.retire_actor(7, 2));
    assert(epoch(1) == e3);
    assert(r.retire_actor(7, 1));
    assert(!epoch(1) && r.member_count(1) == 0 && r.member_count(2) == 0);
    assert(r.register_actor(7, 2));
    assert(r.join(fresh, 7, 2));
    assert(!epoch(1));
    const auto e4 = epoch(2);
    assert(e4 && *e4 > *e3);
    assert(r.register_actor(8, 1));
    assert(r.join(fresh, 8, 1));
    assert(r.register_actor(9, 1));
    bool full = false;
    try { r.join(fresh, 9, 1); } catch (const std::logic_error&) { full = true; }
    assert(full && r.member_count(1) == 2 && r.membership_count(9, 1) == 0);
    assert(r.with_locked_view([](const auto& v) {
        return v.contains(1, 7, 2) && v.contains(1, 8, 1) &&
               !v.contains(1, 9, 1) && v.group_exists(1) && !v.group_exists(3);
    }));
    std::cout << "MEMBERSHIP_EDGE_EPOCH_HOST_PASS; NOT_GUEST_PARITY\n";
}
