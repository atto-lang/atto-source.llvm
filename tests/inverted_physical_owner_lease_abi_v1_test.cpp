#include "oreslang/types/InvertedPhysicalOwnerLeaseAbiV1.hpp"

#include <atomic>
#include <array>
#include <thread>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>
#include <set>
#include <limits>
#include <type_traits>

namespace {
using oreslang::dop::mir::InvertedPhysicalOwnerV1;
using oreslang::dop::mir::InvertedPhysicalOwnerRuntimeV1;
using oreslang::dop::mir::InvertedOwnerLeaseAbiStatusV1;
using oreslang::dop::physical_v1::LayoutKind;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

oreslang::InvertedStructDecl declaration() {
    oreslang::InvertedStructDecl d;
    d.name = "AbiCell";
    d.fields = {
        {"id", oreslang::InvertedScalarKind::I64, true, 0},
        {"enabled", oreslang::InvertedScalarKind::Bool, true, 0},
        {"weight", oreslang::InvertedScalarKind::F64, true, 0}
    };
    return d;
}
}

int main() {
    using Status = InvertedOwnerLeaseAbiStatusV1;
    using Scope = InvertedPhysicalOwnerRuntimeV1::ExecutionScope;
    static_assert(!std::is_copy_constructible_v<Scope> && !std::is_move_constructible_v<Scope>);
    static_assert(!std::is_copy_assignable_v<Scope> && !std::is_move_assignable_v<Scope>);
    // Existing ABI pins survive a cross-thread cancellation. New acquisitions
    // and structural mutations fail, but release is still exact-thread/scope.
    for (unsigned i=0; i<64; ++i) {
        InvertedPhysicalOwnerRuntimeV1 r;
        const auto domain=r.activate_new_domain();
        auto owner=std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()),2,LayoutKind::aos);
        owner->append_zeroed_row();
        std::optional<oreslang::dop::mir::OwnerScopeSignalV1::Handle> old;
        std::uint64_t handle=0;
        {
            Scope s(r,domain);
            old.emplace(s.cancellation_handle());
            handle=r.register_owner(owner);
            std::uint64_t lease=0,width=0,extent=0,generation=0;
            void* cell=nullptr;
            require(r.acquire(handle,0,"id",1,owner->generation(),&lease,nullptr,&cell,&width,&extent,&generation)==Status::Ok,
                    "initial write pin failed");
            const std::int64_t value=static_cast<std::int64_t>(i)+17;
            std::memcpy(cell,&value,sizeof(value));
            std::thread cancel([&]{ require(old->cancel(),"cross-thread cancellation failed"); });
            cancel.join();
            require(!old->cancel(),"duplicate cancellation succeeded");
            std::int64_t read=0;
            std::memcpy(&read,cell,sizeof(read));
            require(read==value,"cancel revoked existing write pin");
            const void* denied_cell=nullptr;
            std::uint64_t denied=99,w=99,e=99,g=99;
            require(r.acquire(handle,0,"id",0,owner->generation(),&denied,&denied_cell,nullptr,&w,&e,&g)==Status::AccessDenied &&
                    denied==0 && denied_cell==nullptr && w==0 && e==0 && g==0,"cancelled scope admitted read");
            require(r.release(lease)==Status::Ok,"cleanup release denied");
            std::uint64_t row=99,next=99;
            require(r.append_row(handle,owner->generation(),&row,&next)==Status::AccessDenied &&
                    row==0 && next==0,"cancelled scope admitted append");
            bool nested_denied=false;
            try { Scope nested(r,domain); } catch(const std::logic_error&) { nested_denied=true; }
            require(nested_denied,"cancelled parent admitted nested scope");
            require(r.current_scope_has_no_leases(),"cleanup leaked lease");
        }
        require(!old->cancel(),"expired scope signal accepted");
        {
            Scope fresh(r,domain);
            require(!old->cancel(),"stale signal affected replacement");
            std::uint64_t lease=0,w=0,e=0,g=0;
            const void* cell=nullptr;
            require(r.acquire(handle,0,"id",0,owner->generation(),&lease,&cell,nullptr,&w,&e,&g)==Status::Ok,"replacement admission denied");
            require(r.release(lease)==Status::Ok,"replacement cleanup denied");
        }
        require(r.begin_domain_retirement(domain) && r.finish_domain_retirement(domain),"cancelled domain failed quiescent retirement");
    }
    // Exercise the real shared issuer with an isolated counter, not global state.
    {
        constexpr auto max = std::numeric_limits<std::uint64_t>::max();
        std::atomic<std::uint64_t> counter{max-64};
        std::array<std::vector<std::uint64_t>,8> ids;
        std::array<unsigned,8> denials{};
        std::array<std::thread,8> workers;
        for (std::size_t i=0;i<workers.size();++i) {
            workers[i]=std::thread([&,i]{
                for (unsigned j=0;j<16;++j) {
                    std::uint64_t out=99;
                    if (oreslang::dop::mir::owner_lease_detail::issue_identity(counter,out))
                        ids[i].push_back(out);
                    else { require(out==0,"denied issuer exposed identity"); ++denials[i]; }
                }
            });
        }
        for (auto& t:workers) t.join();
        std::set<std::uint64_t> unique;
        unsigned count=0, denied=0;
        for (std::size_t i=0;i<ids.size();++i) {
            denied+=denials[i];
            for (auto v:ids[i]) { require(v>=max-64 && v<max,"identity escaped range"); unique.insert(v); ++count; }
        }
        require(count==64 && unique.size()==64 && denied==64 && counter.load()==max,
                "concurrent issuer exhaustion mismatch");
        for (unsigned i=0;i<16;++i) {
            std::uint64_t out=99;
            require(!oreslang::dop::mir::owner_lease_detail::issue_identity(counter,out) && out==0,
                    "terminal exhaustion was not preserved");
        }
    }
    // A denied retirement must not partially close an earlier owner.
    {
        InvertedPhysicalOwnerRuntimeV1 r;
        const auto d=r.activate_new_domain();
        auto first=std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()),1,LayoutKind::aos);
        auto second=std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()),1,LayoutKind::aos);
        first->append_zeroed_row(); second->append_zeroed_row();
        const auto first_backing=first->retained_backing_capacity_bytes();
        const auto second_backing=second->retained_backing_capacity_bytes();
        require(first_backing>0 && second_backing>0,"missing initial backing");
        std::optional<InvertedPhysicalOwnerV1::AccessLease> pin;
        {
            Scope s(r,d);
            r.register_owner(first); r.register_owner(second);
            pin.emplace(second->issue(0,"id",oreslang::dop::mir::InvertedOwnerAccessKindV1::Read));
            require(r.begin_domain_retirement(d),"begin multi-owner retirement failed");
        }
        require(!r.finish_domain_retirement(d),"pinned later owner failed to block retirement");
        require(first->length()==1 && second->length()==1,"denial partially closed owners");
        require(first->owner_id()!=0 && second->owner_id()!=0,"denial partially revoked identities");
        require(second->active_lease_count()==1,"denial lost pinned owner accounting");
        require(first->retained_backing_capacity_bytes()==first_backing &&
                second->retained_backing_capacity_bytes()==second_backing,"denial reclaimed backing");
        auto other=first->issue(0,"id",oreslang::dop::mir::InvertedOwnerAccessKindV1::Read);
        other.release(); pin.reset();
        require(r.finish_domain_retirement(d),"quiescent multi-owner retirement failed");
        for (const auto& p:{first,second}) {
            bool denied=false;
            try { (void)p->length(); } catch(const std::logic_error&) { denied=true; }
            require(denied,"retirement failed to close all owners");
            require(p->owner_id()==0 && p->quiescent(),"retired owner identity or lease debt");
            require(p->retained_backing_capacity_bytes()==0,"retired domain retained backing");
        }
    }
    // Stale releases cannot consume fresh or unrelated live reader records.
    {
        InvertedPhysicalOwnerRuntimeV1 r;
        auto p=std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()),1,LayoutKind::aos);
        p->append_zeroed_row();
        const auto h=r.register_owner(p), generation=p->generation();
        std::vector<std::uint64_t> retired;
        {
            Scope s(r,0);
            for(unsigned i=0;i<64;++i) {
                std::uint64_t a=0,b=0,c=0,w=0,e=0,g=0;
                const void *pa=nullptr,*pb=nullptr,*pc=nullptr;
                require(r.acquire(h,0,"id",0,generation,&a,&pa,nullptr,&w,&e,&g)==Status::Ok,"old read acquire");
                require(r.acquire(h,0,"enabled",0,generation,&b,&pb,nullptr,&w,&e,&g)==Status::Ok,"unrelated read acquire");
                require(r.release(a)==Status::Ok,"old release");
                retired.push_back(a);
                require(r.acquire(h,0,"id",0,generation,&c,&pc,nullptr,&w,&e,&g)==Status::Ok,"fresh read acquire");
                for(auto old:retired) {
                    require(old!=c && old!=b && r.release(old)==Status::UnknownLease,"stale release accepted");
                    require(r.active_lease_count()==2,"stale release changed registry");
                    std::uint64_t denied=99; void* write=nullptr;
                    require(r.acquire(h,0,"id",1,generation,&denied,nullptr,&write,&w,&e,&g)==Status::AccessDenied
                            && denied==0 && write==nullptr,"stale release removed reader exclusion");
                }
                require(r.release(c)==Status::Ok && r.release(b)==Status::Ok,"live readers not releasable");
            }
        }
        {
            Scope later(r,0);
            std::uint64_t fresh=0,w=0,e=0,g=0; const void* cell=nullptr;
            require(r.acquire(h,0,"id",0,generation,&fresh,&cell,nullptr,&w,&e,&g)==Status::Ok,"later read");
            for(auto old:retired) require(r.release(old)==Status::UnknownLease && r.active_lease_count()==1,
                "later stale release modified live registry");
            require(r.release(fresh)==Status::Ok && r.unregister_owner(h),"later cleanup failed");
        }
    }
    // Domain-zero is a trusted-host compatibility scope, not an exemption
    // from scope-bound lease cleanup.
    {
        InvertedPhysicalOwnerRuntimeV1 host_runtime;
        InvertedPhysicalOwnerRuntimeV1::ExecutionScope host_scope(host_runtime, 0);
        auto host_owner = std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()), 1, LayoutKind::aos);
        host_owner->append_zeroed_row();
        const auto host_handle = host_runtime.register_owner(host_owner);
        const auto host_generation = host_owner->generation();
        std::uint64_t host_token = 0, host_width = 0, host_extent = 0, host_actual = 0;
        const void* host_cell = nullptr;
        require(host_runtime.acquire(host_handle, 0, "id", 0, host_generation,
            &host_token, &host_cell, nullptr, &host_width, &host_extent, &host_actual)
            == Status::Ok, "domain-zero host compatibility acquire failed");
        require(!host_runtime.current_scope_has_no_leases(),
            "domain-zero scope ignored its active ABI lease");
        require(host_runtime.release(host_token) == Status::Ok,
            "domain-zero host compatibility release failed");
        require(host_runtime.current_scope_has_no_leases(),
            "domain-zero scope stayed non-quiescent after release");
        require(host_runtime.unregister_owner(host_handle),
            "domain-zero host compatibility unregister failed");
    }
    // A token minted by registry A must not alias B's active token even
    // when the caller is legitimately executing in B's scope.
    {
        InvertedPhysicalOwnerRuntimeV1 a, b;
        auto make_owner = [] {
            auto p = std::make_shared<InvertedPhysicalOwnerV1>(
                oreslang::dop::hir::Layout::from_decl(declaration()),1,LayoutKind::aos);
            p->append_zeroed_row(); return p;
        };
        auto oa=make_owner(), ob=make_owner();
        const auto ha=a.register_owner(oa), hb=b.register_owner(ob);
        InvertedPhysicalOwnerRuntimeV1::ExecutionScope sa(a,0);
        std::uint64_t ta=0,tb=0,w=0,e=0,g=0;
        const void* cell=nullptr;
        require(a.acquire(ha,0,"id",0,oa->generation(),&ta,&cell,nullptr,&w,&e,&g)==Status::Ok,
            "registry A token acquisition failed");
        {
            InvertedPhysicalOwnerRuntimeV1::ExecutionScope sb(b,0);
            require(b.acquire(hb,0,"id",0,ob->generation(),&tb,&cell,nullptr,&w,&e,&g)==Status::Ok,
                "registry B token acquisition failed");
            require(ta!=tb,"cross-registry lease token identity alias");
            require(b.release(ta)==Status::UnknownLease && b.active_lease_count()==1,
                "foreign token consumed unrelated registry lease");
            require(b.release(tb)==Status::Ok,"registry B own token release failed");
            require(b.unregister_owner(hb),"registry B unregister failed");
        }
        require(a.release(ta)==Status::Ok && a.unregister_owner(ha),"registry A cleanup failed");
    }
    // Domain-zero scopes must not be usable in an unrelated runtime registry.
    {
        InvertedPhysicalOwnerRuntimeV1 first, second;
        auto target = std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()), 1, LayoutKind::aos);
        target->append_zeroed_row();
        const auto h = second.register_owner(target);
        const auto g = target->generation();
        {
            InvertedPhysicalOwnerRuntimeV1::ExecutionScope scope(first, 0);
            std::uint64_t token = 99, w = 99, e = 99, actual = 99;
            const void* cell = nullptr;
            require(second.acquire(h, 0, "id", 0, g, &token, &cell,
                nullptr, &w, &e, &actual) == Status::AccessDenied &&
                token == 0 && cell == nullptr && w == 0 && e == 0 && actual == 0,
                "foreign registry accepted a domain-zero scope");
            require(!second.unregister_owner(h), "foreign scope unregistered owner");
            require(second.active_lease_count() == 0, "foreign scope leaked a lease");
            bool registration_denied = false;
            auto fresh = std::make_shared<InvertedPhysicalOwnerV1>(
                oreslang::dop::hir::Layout::from_decl(declaration()), 1, LayoutKind::aos);
            try { second.register_owner(fresh); }
            catch (const std::logic_error&) { registration_denied = true; }
            require(registration_denied, "foreign scope registered an owner");
            {
                InvertedPhysicalOwnerRuntimeV1::ExecutionScope nested(second, 0);
                require(second.acquire(h, 0, "id", 0, g, &token, &cell,
                    nullptr, &w, &e, &actual) == Status::Ok, "nested registry acquire failed");
                require(second.release(token) == Status::Ok, "nested registry release failed");
            }
            require(!second.unregister_owner(h), "nested registry scope was not restored");
        }
        require(second.unregister_owner(h), "unscoped trusted host cleanup failed");
    }
    InvertedPhysicalOwnerRuntimeV1 runtime;
    auto owner = std::make_shared<InvertedPhysicalOwnerV1>(
        oreslang::dop::hir::Layout::from_decl(declaration()),
        4, LayoutKind::aos);
    require(owner->append_zeroed_row() == 0, "row append failed");
    const auto handle = runtime.register_owner(owner);
    const auto generation = owner->generation();

    // The runtime returns only the selected cell, with its width and the
    // complete allocation extent. It never exposes an allocation-base API.
    std::uint64_t write_token = 0, width = 0, extent = 0, actual_generation = 0;
    void* writable_cell = nullptr;
    const auto write_status = runtime.acquire(
        handle, 0, "id", 1, generation, &write_token, nullptr, &writable_cell,
        &width, &extent, &actual_generation);
    require(write_status == Status::Ok, "write lease acquisition failed");
    require(write_token != 0 && writable_cell != nullptr && width == 8 &&
            extent == owner->byte_extent() && actual_generation == generation,
            "write lease metadata mismatch");
    const std::int64_t expected = 0x102030405060708LL;
    std::memcpy(writable_cell, &expected, sizeof(expected));

    // An active writer excludes all readers and structural mutation.
    std::uint64_t blocked_token = 0, ignored_width = 0, ignored_extent = 0, ignored_gen = 0;
    const void* readonly_cell = nullptr;
    require(runtime.acquire(handle, 0, "id", 0, generation, &blocked_token,
            &readonly_cell, nullptr, &ignored_width, &ignored_extent, &ignored_gen)
            == Status::AccessDenied,
            "read was admitted while a writer held the cell");
    try { (void)owner->append_zeroed_row(); }
    catch (const std::logic_error&) { /* expected */ }
    require(owner->length() == 1, "append changed length during active lease");
    Status foreign_release = Status::InternalError;
    std::thread foreign([&] { foreign_release = runtime.release(write_token); });
    foreign.join();
    require(foreign_release == Status::AccessDenied, "foreign thread released active lease");
    require(runtime.active_lease_count() == 1, "foreign release changed lease registry");
    require(runtime.release(write_token) == Status::Ok, "write lease release failed");
    require(runtime.release(write_token) == Status::UnknownLease,
            "double release did not fail closed");

    // Read lease exposes a const cell pointer and preserves write/read bytes.
    std::uint64_t read_token = 0;
    require(runtime.acquire(handle, 0, "id", 0, generation, &read_token,
            &readonly_cell, nullptr, &width, &extent, &actual_generation) == Status::Ok,
            "read lease acquisition failed");
    std::int64_t observed = 0;
    std::memcpy(&observed, readonly_cell, sizeof(observed));
    require(observed == expected, "runtime ABI read-back mismatch");
    require(runtime.acquire(handle, 0, "id", 1, generation, &blocked_token,
            nullptr, &writable_cell, &ignored_width, &ignored_extent, &ignored_gen)
            == Status::AccessDenied,
            "write was admitted while a reader held the cell");

    // Multiple shared readers may coexist and observe the same owner bytes.
    std::uint64_t second_read_token = 0;
    const void* second_read_cell = nullptr;
    require(runtime.acquire(handle, 0, "id", 0, generation, &second_read_token,
            &second_read_cell, nullptr, &ignored_width, &ignored_extent, &ignored_gen)
            == Status::Ok,
            "second compatible read lease was refused");
    std::int64_t second_readback = 0;
    std::memcpy(&second_readback, second_read_cell, sizeof(second_readback));
    require(second_readback == expected, "concurrent read lease observed different bytes");
    require(runtime.release(second_read_token) == Status::Ok,
            "second read lease release failed");
    require(runtime.release(read_token) == Status::Ok, "read lease release failed");

    // A real structural mutation advances generation. The old generation
    // must now be rejected even though the row itself remains in bounds.
    require(owner->append_zeroed_row() == 1, "second row append failed");
    const auto next_generation = owner->generation();
    require(next_generation == generation + 1, "owner generation did not advance");

    // Stale generations, invalid fields and out-of-bounds rows reject before a pointer is returned.
    std::uint64_t rejected_token = 0;
    require(runtime.acquire(handle, 0, "id", 0, generation,
            &rejected_token, &readonly_cell, nullptr, &width, &extent, &actual_generation)
            == Status::StaleGeneration && rejected_token == 0 && readonly_cell == nullptr,
            "pre-mutation generation did not fail closed");
    require(runtime.acquire(handle, 0, "missing", 0, next_generation,
            &rejected_token, &readonly_cell, nullptr, &width, &extent, &actual_generation)
            == Status::AccessDenied && rejected_token == 0 && readonly_cell == nullptr,
            "unknown field did not fail closed");

    // A bounded C ABI field name must be NUL-terminated within the limit.
    // A full-width nonterminated buffer is rejected and every output is zeroed.
    char overlong_field[64];
    std::memset(overlong_field, 'x', sizeof(overlong_field));
    rejected_token = 99;
    readonly_cell = reinterpret_cast<const void*>(static_cast<std::uintptr_t>(1));
    width = extent = actual_generation = 99;
    require(runtime.acquire(handle, 0, overlong_field, 0, next_generation,
            &rejected_token, &readonly_cell, nullptr, &width, &extent,
            &actual_generation) == Status::InvalidArgument,
            "unterminated field buffer was not rejected");
    require(rejected_token == 0 && readonly_cell == nullptr &&
            width == 0 && extent == 0 && actual_generation == 0,
            "invalid field buffer published ABI outputs");
    require(runtime.acquire(handle, 2, "id", 0, next_generation,
            &rejected_token, &readonly_cell, nullptr, &width, &extent, &actual_generation)
            == Status::AccessDenied && rejected_token == 0 && readonly_cell == nullptr,
            "out-of-bounds row did not fail closed");
    require(runtime.acquire(handle, 0, "id", 0, generation,
            nullptr, &readonly_cell, nullptr, &width, &extent, &actual_generation)
            == Status::InvalidArgument,
            "null output was not rejected");

    // Unregister prevents new acquisition. The active lease's AccessLease
    // still owns the backing State, so bytes remain valid after owner teardown.
    require(runtime.acquire(handle, 0, "id", 1, next_generation, &write_token, nullptr,
            &writable_cell, &width, &extent, &actual_generation) == Status::Ok,
            "final pin lease acquisition failed");
    require(runtime.unregister_owner(handle), "owner unregister failed");
    require(!runtime.unregister_owner(handle), "duplicate unregister succeeded");
    bool direct_issue_rejected = false;
    try { (void)owner->issue(0, "id", oreslang::dop::mir::InvertedOwnerAccessKindV1::Read); }
    catch (const std::logic_error&) { direct_issue_rejected = true; }
    require(direct_issue_rejected, "unregistered owner still issued direct leases");
    owner.reset(); // destructor closes/drops owner; active lease still pins State
    const std::int64_t pinned_value = 987654321;
    std::memcpy(writable_cell, &pinned_value, sizeof(pinned_value));
    std::int64_t pinned_readback = 0;
    std::memcpy(&pinned_readback, writable_cell, sizeof(pinned_readback));
    require(pinned_readback == pinned_value, "active lease did not pin backing bytes");
    require(runtime.acquire(handle, 0, "id", 0, next_generation, &rejected_token,
            &readonly_cell, nullptr, &width, &extent, &actual_generation)
            == Status::UnknownOwner,
            "unregistered owner accepted a new lease");
    require(runtime.release(write_token) == Status::Ok, "final lease release failed");
    require(runtime.release(write_token) == Status::UnknownLease,
            "final lease double release succeeded");
    require(runtime.active_lease_count() == 0, "lease registry leaked an active token");

    // Race explicit close against acquisition while the owner object remains alive.
    for (int iteration = 0; iteration < 128; ++iteration) {
        InvertedPhysicalOwnerRuntimeV1 concurrent;
        auto target = std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()), 1, LayoutKind::aos);
        target->append_zeroed_row();
        const auto h = concurrent.register_owner(target);
        const auto g = target->generation();
        std::atomic<bool> start{false};
        std::thread closer([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            target->close();
        });
        start.store(true, std::memory_order_release);
        std::uint64_t token = 0, w = 0, e = 0, actual = 0;
        const void* cell = nullptr;
        const auto result = concurrent.acquire(h, 0, "id", 0, g, &token,
            &cell, nullptr, &w, &e, &actual);
        closer.join();
        require(target->owner_id() == 0, "closed owner exposed public identity");
        require(result == Status::Ok || result == Status::AccessDenied,
            "unexpected close/acquire result");
        if (result == Status::Ok) {
            std::int64_t value = -1;
            std::memcpy(&value, cell, sizeof(value));
            require(value == 0, "close invalidated pinned cell");
            require(concurrent.release(token) == Status::Ok, "close race release failed");
        } else {
            require(token == 0 && cell == nullptr, "closed owner published cell");
        }
        require(concurrent.acquire(h, 0, "id", 0, g, &token,
            &cell, nullptr, &w, &e, &actual) == Status::AccessDenied,
            "closed owner admitted new lease");
        require(concurrent.active_lease_count() == 0, "close race leaked lease");
        require(target->quiescent() && target->active_lease_count() == 0,
                "closed owner retained lease debt");
    }

    // Distinct trusted domains on the same scheduler thread, with execution
    // scope accounting preventing retirement while a turn is still active.
    {
        InvertedPhysicalOwnerRuntimeV1 isolated;
        const auto a = isolated.activate_new_domain();
        const auto b = isolated.activate_new_domain();
        auto target = std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()), 1, LayoutKind::aos);
        target->append_zeroed_row();
        std::optional<InvertedPhysicalOwnerV1::AccessLease> direct_owner_lease;
        const auto h = [&] {
            InvertedPhysicalOwnerRuntimeV1::ExecutionScope actor_a(isolated, a);
            const auto registered = isolated.register_owner(target);
            const auto g = target->generation();
            std::uint64_t token = 0, w = 0, e = 0, actual = 0;
            const void* cell = nullptr;
            require(isolated.acquire(registered, 0, "id", 0, g, &token, &cell,
                nullptr, &w, &e, &actual) == Status::Ok, "own domain acquisition failed");
            require(!isolated.current_scope_has_no_leases(),
                "scope reported quiescent while an ABI lease remained active");
            {
                InvertedPhysicalOwnerRuntimeV1::ExecutionScope nested_same_domain(isolated, a);
                require(isolated.release(token) == Status::AccessDenied,
                    "nested execution scope released outer scope lease");
            }
            {
                InvertedPhysicalOwnerRuntimeV1::ExecutionScope actor_b(isolated, b);
                std::uint64_t denied = 99;
                const void* denied_cell = cell;
                require(isolated.acquire(registered, 0, "id", 0, g, &denied,
                    &denied_cell, nullptr, &w, &e, &actual) == Status::AccessDenied,
                    "foreign domain acquired owner");
                require(denied == 0 && denied_cell == nullptr, "foreign domain exposed cell");
                require(isolated.release(token) == Status::AccessDenied,
                    "foreign domain released lease");
                require(!isolated.unregister_owner(registered), "foreign domain unregistered owner");
                require(isolated.active_lease_count() == 1, "foreign domain changed lease count");
            }
            require(isolated.begin_domain_retirement(a), "retirement failed");
            require(!isolated.finish_domain_retirement(a),
                "retirement completed while execution scope was still active");
            std::uint64_t denied = 0;
            const void* denied_cell = nullptr;
            require(isolated.acquire(registered, 0, "id", 0, g, &denied,
                &denied_cell, nullptr, &w, &e, &actual) == Status::AccessDenied,
                "retiring domain acquired");
            require(isolated.release(token) == Status::Ok, "retiring domain could not release lease");
            require(isolated.current_scope_has_no_leases(),
                "scope remained non-quiescent after its ABI lease was released");
            direct_owner_lease.emplace(target->issue(0, "id",
                oreslang::dop::mir::InvertedOwnerAccessKindV1::Read));
            require(!isolated.unregister_owner(registered),
                "unregister ignored direct owner lease outside registry");
            require(!isolated.finish_domain_retirement(a),
                "retirement ignored active execution scope after lease release");
            return registered;
        }();
        require(!isolated.finish_domain_retirement(a),
            "retirement ignored a direct owner lease outside the registry");
        direct_owner_lease.reset();
        require(isolated.finish_domain_retirement(a), "quiescent retirement failed");
        bool retired_owner_rejected = false;
        try { (void)target->issue(0, "id", oreslang::dop::mir::InvertedOwnerAccessKindV1::Read); }
        catch (const std::logic_error&) { retired_owner_rejected = true; }
        require(retired_owner_rejected, "retired domain owner still issued direct leases");
        bool retired_append_rejected = false;
        try { (void)target->append_zeroed_row(); }
        catch (const std::logic_error&) { retired_append_rejected = true; }
        require(retired_append_rejected, "retired domain owner still accepted mutation");
        bool retired_scope_rejected = false;
        try { InvertedPhysicalOwnerRuntimeV1::ExecutionScope retired(isolated, a); }
        catch (const std::logic_error&) { retired_scope_rejected = true; }
        require(retired_scope_rejected, "retired domain execution scope was recreated");
        require(isolated.active_lease_count() == 0, "retired domain leaked leases");
        (void)h;
    }

    // Race direct trusted-host lease issuance against unregister. The
    // outcome must be atomic: either issue wins and unregister refuses, or
    // unregister closes the owner and issue refuses.
    for (int iteration = 0; iteration < 128; ++iteration) {
        InvertedPhysicalOwnerRuntimeV1 racing;
        const auto domain = racing.activate_new_domain();
        InvertedPhysicalOwnerRuntimeV1::ExecutionScope scope(racing, domain);
        auto target = std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(declaration()), 1, LayoutKind::aos);
        target->append_zeroed_row();
        const auto handle = racing.register_owner(target);
        std::atomic<bool> start{false};
        std::atomic<bool> acquired{false};
        std::atomic<bool> unexpected_error{false};
        std::atomic<bool> release_direct{false};
        std::thread issuer([&] {
            while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
            std::unique_ptr<InvertedPhysicalOwnerV1::AccessLease> direct;
            try {
                direct = std::make_unique<InvertedPhysicalOwnerV1::AccessLease>(
                    target->issue(0, "id", oreslang::dop::mir::InvertedOwnerAccessKindV1::Read));
                acquired.store(true, std::memory_order_release);
            } catch (const std::logic_error&) {
                acquired.store(false, std::memory_order_release);
            } catch (...) {
                unexpected_error.store(true, std::memory_order_release);
            }
            while (!release_direct.load(std::memory_order_acquire)) std::this_thread::yield();
            direct.reset();
        });
        start.store(true, std::memory_order_release);
        const bool unregistered = racing.unregister_owner(handle);
        release_direct.store(true, std::memory_order_release);
        issuer.join();
        require(!unexpected_error.load(std::memory_order_acquire),
            "unexpected direct issue/unregister race exception");
        require(acquired.load(std::memory_order_acquire) != unregistered,
            "direct issue and unregister did not have one atomic winner");
        if (!unregistered)
            require(racing.unregister_owner(handle),
                "unregister did not succeed after direct lease release");
        require(!racing.unregister_owner(handle),
            "duplicate unregister succeeded after issue/unregister race");
    }

    // Exercise the exported C ABI wrappers against their process registry.
    auto& global_runtime = oreslang::dop::mir::inverted_physical_owner_runtime_v1();
    InvertedPhysicalOwnerRuntimeV1::ExecutionScope guest_domain(global_runtime, global_runtime.activate_new_domain());
    // Atomic pair push: exact schema, immutable initialization, failed append
    // leaves both values and geometry untouched, across all physical layouts.
    for (const auto kind : {LayoutKind::aos, LayoutKind::soa, LayoutKind::aosoa, LayoutKind::soaos}) {
        oreslang::InvertedStructDecl d;
        d.name="Pair";
        d.fields={{"left",oreslang::InvertedScalarKind::I64,true,0},
                  {"right",oreslang::InvertedScalarKind::I64,false,0}};
        auto pair=std::make_shared<InvertedPhysicalOwnerV1>(
            oreslang::dop::hir::Layout::from_decl(d),2,kind,kind==LayoutKind::aosoa?4u:1u,
            kind==LayoutKind::soaos?std::vector<std::vector<std::uint32_t>>{{0},{1}}:
            std::vector<std::vector<std::uint32_t>>{});
        const auto handle=global_runtime.register_owner(pair);
        const auto gen=pair->generation();
        auto ok=static_cast<std::int32_t>(Status::Ok);
        require(atto_inverted_owner_validate_i64_pair_v1(handle,gen,"Pair","left","right",1,2)==ok,
            "exact pair schema rejected");
        require(atto_inverted_owner_validate_i64_pair_v1(handle,gen,"Other","left","right",1,2)!=ok &&
                atto_inverted_owner_validate_i64_pair_v1(handle,gen,"Pair","right","left",1,2)!=ok &&
                atto_inverted_owner_validate_i64_pair_v1(handle,gen,"Pair","left","right",3,2)!=ok &&
                atto_inverted_owner_validate_i64_pair_v1(handle,gen,"Pair","left","right",1,3)!=ok,
            "nominal/order/mutability/capacity substitution accepted");
        std::uint64_t row=99,next=99;
        require(atto_inverted_owner_append_i64_pair_v1(handle,gen,1,11,12,&row,&next)!=ok &&
            row==0 && next==0 && pair->length()==0 && pair->generation()==gen,
            "wrong row mutated owner");
        require(atto_inverted_owner_append_i64_pair_v1(handle,gen,0,11,12,&row,&next)==ok &&
            row==0 && next==gen+1 && pair->length()==1,"atomic pair append failed");
        require(atto_inverted_owner_append_i64_pair_v1(handle,gen,1,99,99,&row,&next)!=ok &&
            row==0 && next==0 && pair->length()==1 && pair->generation()==gen+1,
            "stale pair append changed owner");
        {
            auto l=pair->issue(0,"left",oreslang::dop::mir::InvertedOwnerAccessKindV1::Read);
            auto rr=pair->issue(0,"right",oreslang::dop::mir::InvertedOwnerAccessKindV1::Read);
            std::int64_t left=0,right=0;
            std::memcpy(&left,l.read_cell(),8); std::memcpy(&right,rr.read_cell(),8);
            require(left==11 && right==12,"partially initialized pair");
            require(atto_inverted_owner_append_i64_pair_v1(handle,gen+1,1,99,99,&row,&next)!=ok &&
                row==0 && next==0 && pair->length()==1,"live lease allowed append");
        }
        bool immutable_denied=false;
        try { (void)pair->issue(0,"right",oreslang::dop::mir::InvertedOwnerAccessKindV1::Write); }
        catch(const std::logic_error&) { immutable_denied=true; }
        require(immutable_denied,"immutable field became writable after initialization");
        require(global_runtime.unregister_owner(handle),"pair cleanup failed");
    }
    // Source-level push must append through the owner ABI, not a shadow
    // stack buffer. Stale generation, active lease and capacity denial must
    // be failure-atomic for both output values and owner geometry.
    auto append_owner = std::make_shared<InvertedPhysicalOwnerV1>(
        oreslang::dop::hir::Layout::from_decl(declaration()), 2, LayoutKind::aos);
    const auto append_handle = global_runtime.register_owner(append_owner);
    const auto initial_generation = append_owner->generation();
    std::uint64_t appended_row = 99, appended_generation = 99;
    require(atto_inverted_owner_append_row_v1(append_handle, initial_generation,
            &appended_row, &appended_generation) == static_cast<std::int32_t>(Status::Ok),
            "owner ABI append row zero failed");
    require(appended_row == 0 && appended_generation == initial_generation + 1 &&
            append_owner->length() == 1, "owner ABI append did not atomically advance geometry");
    appended_row = 99;
    appended_generation = 99;
    require(atto_inverted_owner_append_row_v1(append_handle, initial_generation,
            &appended_row, &appended_generation) == static_cast<std::int32_t>(Status::StaleGeneration),
            "stale owner ABI append was admitted");
    require(appended_row == 0 && appended_generation == 0 && append_owner->length() == 1,
            "stale append exposed outputs or changed owner");
    const auto second_generation = append_owner->generation();
    require(atto_inverted_owner_append_row_v1(append_handle, second_generation,
            &appended_row, &appended_generation) == static_cast<std::int32_t>(Status::Ok) &&
            appended_row == 1 && appended_generation == second_generation + 1,
            "owner ABI append row one failed");
    std::uint64_t append_token = 0, append_width = 0, append_extent = 0, append_actual = 0;
    void* append_cell = nullptr;
    require(atto_inverted_owner_acquire_write_v1(append_handle, 0, "id",
            appended_generation, &append_token, &append_cell, &append_width,
            &append_extent, &append_actual) == static_cast<std::int32_t>(Status::Ok),
            "owner ABI append regression could not acquire row");
    const auto expected_while_leased = append_owner->generation();
    appended_row = 99;
    appended_generation = 99;
    require(atto_inverted_owner_append_row_v1(append_handle, expected_while_leased,
            &appended_row, &appended_generation) == static_cast<std::int32_t>(Status::AccessDenied),
            "structural append succeeded while a write lease was active");
    require(appended_row == 0 && appended_generation == 0 && append_owner->length() == 2,
            "lease-conflicted append was not failure atomic");
    require(atto_inverted_owner_release_v1(append_token) == static_cast<std::int32_t>(Status::Ok),
            "owner ABI append regression lease release failed");
    const auto expected_at_capacity = append_owner->generation();
    appended_row = 99;
    appended_generation = 99;
    require(atto_inverted_owner_append_row_v1(append_handle, expected_at_capacity,
            &appended_row, &appended_generation) == static_cast<std::int32_t>(Status::AccessDenied),
            "owner ABI append exceeded capacity");
    require(appended_row == 0 && appended_generation == 0 && append_owner->length() == 2,
            "capacity-denied append was not failure atomic");
    require(global_runtime.unregister_owner(append_handle),
            "owner ABI append regression cleanup failed");
    auto c_owner = std::make_shared<InvertedPhysicalOwnerV1>(
        oreslang::dop::hir::Layout::from_decl(declaration()),
        1, LayoutKind::aos);
    c_owner->append_zeroed_row();
    const auto c_handle = oreslang::dop::mir::inverted_physical_owner_runtime_v1()
        .register_owner(c_owner);
    std::uint64_t c_token = 0, c_width = 0, c_extent = 0, c_generation = 0;
    void* c_cell = nullptr;
    require(atto_inverted_owner_acquire_write_v1(
        c_handle, 0, "id", c_owner->generation(), &c_token, &c_cell,
        &c_width, &c_extent, &c_generation) == static_cast<std::int32_t>(Status::Ok),
        "C ABI acquire failed");
    {
        InvertedPhysicalOwnerRuntimeV1::ExecutionScope unbound(global_runtime, 0);
        std::uint64_t denied = 99, w = 99, e = 99, g = 99;
        const void* cell = c_cell;
        require(atto_inverted_owner_acquire_read_v1(c_handle, 0, "id",
            c_owner->generation(), &denied, &cell, &w, &e, &g)
            == static_cast<std::int32_t>(Status::AccessDenied),
            "unbound guest acquired lease");
        require(denied == 0 && cell == nullptr && w == 0 && e == 0 && g == 0,
            "unbound guest denial exposed metadata");
        require(atto_inverted_owner_release_v1(c_token)
            == static_cast<std::int32_t>(Status::AccessDenied),
            "unbound guest released lease");
    }
    const std::int64_t c_value = 77;
    std::memcpy(c_cell, &c_value, sizeof(c_value));
    require(atto_inverted_owner_release_v1(c_token) == static_cast<std::int32_t>(Status::Ok),
            "C ABI release failed");
    std::uint64_t c_read_token = 0;
    const void* c_read_cell = nullptr;
    require(atto_inverted_owner_acquire_read_v1(
        c_handle, 0, "id", c_owner->generation(), &c_read_token, &c_read_cell,
        &c_width, &c_extent, &c_generation) == static_cast<std::int32_t>(Status::Ok),
        "C ABI read acquire failed");
    std::int64_t c_readback = 0;
    std::memcpy(&c_readback, c_read_cell, sizeof(c_readback));
    require(c_readback == c_value, "C ABI read-back mismatch");
    require(atto_inverted_owner_release_v1(c_read_token) == static_cast<std::int32_t>(Status::Ok),
            "C ABI read release failed");
    require(oreslang::dop::mir::inverted_physical_owner_runtime_v1()
        .unregister_owner(c_handle), "C ABI owner cleanup failed");
    return 0;
}
