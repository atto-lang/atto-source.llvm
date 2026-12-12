#pragma once

// Runtime half of the owner-backed inverted-storage ABI v1.
// Guest code must acquire a lease immediately before its typed cell access
// and release it immediately afterward. The returned pointer addresses only
// the admitted cell, never the owner's allocation base.
#include "oreslang/types/InvertedPhysicalOwnerV1.hpp"
#include "oreslang/types/OwnerScopeSignalV1.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <thread>
#include <vector>

namespace oreslang::dop::mir {

enum class InvertedOwnerLeaseAbiStatusV1 : std::int32_t {
    Ok = 0,
    InvalidArgument = 1,
    UnknownOwner = 2,
    StaleGeneration = 3,
    AccessDenied = 4,
    UnknownLease = 5,
    Exhausted = 6,
    InternalError = 7
};

namespace owner_lease_detail {
// Only unique, nonzero, non-wrapping IDs are issued. Exhaustion is terminal.
// Relaxed CAS suffices for uniqueness; registry mutexes publish lease records.
inline bool issue_identity(std::atomic<std::uint64_t>& counter, std::uint64_t& out) noexcept {
    out = 0;
    auto value = counter.load(std::memory_order_relaxed);
    for (;;) {
        if (value == 0 || value == std::numeric_limits<std::uint64_t>::max()) return false;
        if (counter.compare_exchange_weak(value, value + 1, std::memory_order_relaxed)) {
            out = value;
            return true;
        }
    }
}
} // namespace owner_lease_detail

// Synchronous host ABI only: release is restricted to the acquiring thread.
// Thread identity is not actor identity; suspension/migration is not supported.
// The registry owns registered owners and active leases. Unregistering an
// owner prevents new acquisitions. Existing AccessLease values remain in the
// lease table and pin the backing State until their individual release.
class InvertedPhysicalOwnerRuntimeV1 final {
public:
    using Owner = InvertedPhysicalOwnerV1;
    using OwnerHandle = std::uint64_t;
    using LeaseToken = std::uint64_t;

private:
    mutable std::mutex mutex_;
    struct RegisteredOwner {
        std::shared_ptr<Owner> owner;
        std::uint64_t domain;
    };
    std::map<OwnerHandle, RegisteredOwner> owners_;
    // Trusted host scope only; not a guest-callable authorization interface.
    inline static thread_local InvertedPhysicalOwnerRuntimeV1* current_runtime_{nullptr};
    inline static thread_local std::uint64_t current_domain_{0};
    inline static thread_local std::uint64_t current_scope_token_{0};
    inline static thread_local OwnerScopeSignalV1* current_signal_{nullptr};
    inline static std::atomic<std::uint64_t> next_scope_token_{1};
    struct ActiveLease {
        Owner::AccessLease lease;
        std::thread::id execution_thread;
        std::uint64_t domain;
        std::uint64_t execution_scope_token;
        OwnerHandle owner_handle;
    };
    std::map<LeaseToken, ActiveLease> leases_;
    // Globally unique, not just registry-local: a foreign copied token must
    // never alias another live token inside a different execution registry.
    inline static std::atomic<LeaseToken> next_lease_{1};
    enum class DomainState { Active, Retiring };
    struct DomainRecord { DomainState state{DomainState::Active}; std::size_t active_executions{0}; };
    std::map<std::uint64_t, DomainRecord> domains_;
    bool scope_matches_runtime() const noexcept {
        return current_runtime_ == nullptr || current_runtime_ == this;
    }
    bool domain_active_locked() const {
        if (!scope_matches_runtime()) return false;
        if (current_signal_ && !current_signal_->admits()) return false;
        if (current_domain_ == 0) return true;
        const auto it = domains_.find(current_domain_);
        return it != domains_.end() && it->second.state == DomainState::Active;
    }
    bool has_scope_leases_locked(std::uint64_t token) const {
        for (const auto& entry : leases_)
            if (entry.second.execution_scope_token == token) return true;
        return false;
    }

    static bool valid_field_name(const char* name, std::string_view& out) noexcept {
        if (!name) return false;
        std::size_t length = 0;
        constexpr std::size_t max_name_bytes = 64;
        while (length < max_name_bytes && name[length] != '\0') ++length;
        if (length == 0 || length == max_name_bytes) return false;
        out = std::string_view(name, length);
        return true;
    }

public:
    class ExecutionScope final {
        InvertedPhysicalOwnerRuntimeV1& runtime_;
        const std::uint64_t domain_;
        InvertedPhysicalOwnerRuntimeV1* const previous_runtime_;
        const std::uint64_t previous_;
        const std::uint64_t previous_scope_token_;
        OwnerScopeSignalV1* const previous_signal_;
        OwnerScopeSignalV1 signal_;
        const std::uint64_t scope_token_;
        const std::thread::id execution_thread_;
        bool entered_{false};
    public:
        ExecutionScope(InvertedPhysicalOwnerRuntimeV1& runtime, std::uint64_t domain)
            : runtime_(runtime), domain_(domain), previous_runtime_(current_runtime_), previous_(current_domain_),
              previous_scope_token_(current_scope_token_), previous_signal_(current_signal_),
              signal_(previous_signal_), scope_token_([] {
                  std::uint64_t value = 0;
                  if (!owner_lease_detail::issue_identity(next_scope_token_, value))
                      throw std::overflow_error("execution scope token exhausted");
                  return value;
              }()), execution_thread_(std::this_thread::get_id()) {
            if (previous_signal_ && !previous_signal_->admits())
                throw std::logic_error("cancelled parent scope cannot enter nested scope");
            if (domain_ != 0) {
                std::lock_guard<std::mutex> lock(runtime_.mutex_);
                const auto it = runtime_.domains_.find(domain_);
                if (it == runtime_.domains_.end() || it->second.state != DomainState::Active)
                    throw std::logic_error("execution domain is not active");
                if (it->second.active_executions == std::numeric_limits<std::size_t>::max())
                    throw std::overflow_error("active execution count exhausted");
                ++it->second.active_executions;
                entered_ = true;
            }
            current_runtime_ = &runtime_;
            current_domain_ = domain_;
            current_scope_token_ = scope_token_;
            current_signal_ = &signal_;
        }
        OwnerScopeSignalV1::Handle cancellation_handle() const noexcept { return signal_.handle(); }
        ~ExecutionScope() {
            if (execution_thread_ != std::this_thread::get_id() ||
                current_runtime_ != &runtime_ || current_scope_token_ != scope_token_) std::terminate();
            {
                std::lock_guard<std::mutex> lock(runtime_.mutex_);
                // Every scope token, including the trusted domain-zero
                // compatibility scope, must release its own ABI leases
                // before exit. Once the token disappears they are unreleasable.
                if (runtime_.has_scope_leases_locked(scope_token_)) std::terminate();
                if (entered_) {
                    const auto it = runtime_.domains_.find(domain_);
                    if (it != runtime_.domains_.end() && it->second.active_executions != 0)
                        --it->second.active_executions;
                }
            }
            signal_.finish();
            current_runtime_ = previous_runtime_;
            current_domain_ = previous_;
            current_scope_token_ = previous_scope_token_;
            current_signal_ = previous_signal_;
        }
        ExecutionScope(const ExecutionScope&) = delete;
        ExecutionScope& operator=(const ExecutionScope&) = delete;
        ExecutionScope(ExecutionScope&&) = delete;
        ExecutionScope& operator=(ExecutionScope&&) = delete;
    };
    // Scheduler-facing identity allocator. Zero is reserved for trusted host
    // compatibility; exhaustion is permanent rather than wrapping.
    static std::uint64_t allocate_execution_domain() {
        static std::atomic<std::uint64_t> next{1};
        std::uint64_t candidate = 0;
        if (!owner_lease_detail::issue_identity(next, candidate))
            throw std::overflow_error("execution domain identity exhausted");
        return candidate;
    }
    // Trusted scheduler only. Registry-local lifecycle; identities are never recycled.
    std::uint64_t activate_new_domain() {
        const auto id = allocate_execution_domain();
        std::lock_guard<std::mutex> lock(mutex_);
        domains_.emplace(id, DomainRecord{DomainState::Active, 0});
        return id;
    }
    bool begin_domain_retirement(std::uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = domains_.find(id);
        if (it == domains_.end() || it->second.state != DomainState::Active) return false;
        it->second.state = DomainState::Retiring;
        return true;
    }
    bool finish_domain_retirement(std::uint64_t id) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = domains_.find(id);
        if (it == domains_.end() || it->second.state != DomainState::Retiring) return false;
        if (it->second.active_executions != 0) return false;
        for (const auto& entry : leases_) if (entry.second.domain == id) return false;
        // Lock every owner in ascending globally unique handle order before
        // checking quiescence. A direct host lease cannot slip between the
        // preflight and close; a denied retirement leaves ALL owners unchanged.
        std::vector<std::unique_lock<std::mutex>> owner_locks;
        try {
            for (const auto& entry : owners_) {
                if (entry.second.domain == id)
                    owner_locks.emplace_back(entry.second.owner->state_->mutex);
            }
        } catch (...) {
            return false; // allocation/lock failure precedes any mutation
        }
        for (const auto& entry : owners_) {
            if (entry.second.domain != id) continue;
            const auto& state = *entry.second.owner->state_;
            if (state.readers != 0 || state.writer) return false;
        }
        for (const auto& entry : owners_) {
            if (entry.second.domain == id) {
                auto& state = *entry.second.owner->state_;
                state.closed = true;
                Owner::reclaim_closed_backing_locked(state);
            }
        }
        // Release owner locks before destroying any last owner shared_ptr:
        // its destructor also takes the owner mutex. Closed is terminal.
        owner_locks.clear();
        for (auto owner = owners_.begin(); owner != owners_.end();) {
            if (owner->second.domain == id) owner = owners_.erase(owner);
            else ++owner;
        }
        domains_.erase(it); // absent identities cannot be activated again
        return true;
    }
    static bool has_bound_domain() noexcept { return current_domain_ != 0; }
    InvertedPhysicalOwnerRuntimeV1() = default;
    InvertedPhysicalOwnerRuntimeV1(const InvertedPhysicalOwnerRuntimeV1&) = delete;
    InvertedPhysicalOwnerRuntimeV1& operator=(const InvertedPhysicalOwnerRuntimeV1&) = delete;

    // The owner must be constructed as a shared object by the trusted host.
    // Its globally monotonic owner_id is an identity, not an authorization capability.
    // Only trusted, compiler-verified callers may use this ABI. Actor-domain
    // authorization and pointer non-escape must be enforced before guest use.
    OwnerHandle register_owner(std::shared_ptr<Owner> owner) {
        if (!owner) throw std::invalid_argument("cannot register a null inverted owner");
        const auto handle = owner->owner_id();
        if (handle == 0) throw std::invalid_argument("inverted owner has no identity");
        std::lock_guard<std::mutex> lock(mutex_);
        if (!domain_active_locked()) throw std::logic_error("inactive execution domain");
        const auto inserted = owners_.emplace(handle, RegisteredOwner{std::move(owner), current_domain_}).second;
        if (!inserted) throw std::logic_error("inverted owner handle already registered");
        return handle;
    }

    // Existing leases deliberately survive unregister. The shared State held
    // by each AccessLease keeps bytes alive until release; new acquisitions
    // fail because the owner handle is no longer present.
    bool unregister_owner(OwnerHandle handle) noexcept {
        if (handle == 0 || !scope_matches_runtime()) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = owners_.find(handle);
        if (found == owners_.end() || found->second.domain != current_domain_) return false;
        std::size_t registry_leases = 0;
        for (const auto& lease : leases_)
            if (lease.second.owner_handle == handle) ++registry_leases;
        if (!found->second.owner->close_if_lease_count(registry_leases)) return false;
        owners_.erase(found);
        return true;
    }

    // Guest-visible structural mutation is generation-checked and
    // atomic with the owner's admission lock. Failed appends expose no row
    // or generation and never partially advance the owner.
    InvertedOwnerLeaseAbiStatusV1 append_row(
            OwnerHandle owner_handle, std::uint64_t expected_generation,
            std::uint64_t* row_out, std::uint64_t* generation_out,
            bool require_bound_domain = false) noexcept {
        if (row_out) *row_out = 0;
        if (generation_out) *generation_out = 0;
        if (owner_handle == 0 || !row_out || !generation_out)
            return InvertedOwnerLeaseAbiStatusV1::InvalidArgument;
        if (require_bound_domain && !has_bound_domain())
            return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!domain_active_locked()) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            const auto found = owners_.find(owner_handle);
            if (found == owners_.end()) return InvertedOwnerLeaseAbiStatusV1::UnknownOwner;
            if (found->second.domain != current_domain_)
                return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            std::size_t row = 0;
            std::uint64_t generation = 0;
            if (!found->second.owner->append_zeroed_row_if_generation(
                    expected_generation, row, generation))
                return InvertedOwnerLeaseAbiStatusV1::StaleGeneration;
            *row_out = static_cast<std::uint64_t>(row);
            *generation_out = generation;
            return InvertedOwnerLeaseAbiStatusV1::Ok;
        } catch (const std::overflow_error&) {
            return InvertedOwnerLeaseAbiStatusV1::Exhausted;
        } catch (const std::logic_error&) {
            return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        } catch (...) {
            return InvertedOwnerLeaseAbiStatusV1::InternalError;
        }
    }

    InvertedOwnerLeaseAbiStatusV1 validate_empty_i64_pair(
            OwnerHandle handle, std::uint64_t generation, const char* nominal,
            const char* first, const char* second, std::uint32_t flags,
            std::uint64_t capacity) noexcept {
        std::string_view n,x,y;
        if (!handle || !valid_field_name(nominal,n) || !valid_field_name(first,x) ||
                !valid_field_name(second,y)) return InvertedOwnerLeaseAbiStatusV1::InvalidArgument;
        if (!has_bound_domain()) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!domain_active_locked()) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            const auto it=owners_.find(handle);
            if (it==owners_.end()) return InvertedOwnerLeaseAbiStatusV1::UnknownOwner;
            if (it->second.domain!=current_domain_) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            return it->second.owner->validate_empty_i64_pair(generation,n,x,y,flags,capacity)
                ? InvertedOwnerLeaseAbiStatusV1::Ok : InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        } catch (const std::logic_error&) { return InvertedOwnerLeaseAbiStatusV1::AccessDenied; }
        catch (...) { return InvertedOwnerLeaseAbiStatusV1::InternalError; }
    }

    InvertedOwnerLeaseAbiStatusV1 append_i64_pair(
            OwnerHandle handle, std::uint64_t generation, std::uint64_t expected_row,
            std::int64_t first, std::int64_t second, std::uint64_t* row_out,
            std::uint64_t* generation_out) noexcept {
        if (row_out) *row_out=0;
        if (generation_out) *generation_out=0;
        if (!handle || !row_out || !generation_out || row_out==generation_out)
            return InvertedOwnerLeaseAbiStatusV1::InvalidArgument;
        if (!has_bound_domain()) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!domain_active_locked()) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            const auto it=owners_.find(handle);
            if (it==owners_.end()) return InvertedOwnerLeaseAbiStatusV1::UnknownOwner;
            if (it->second.domain!=current_domain_) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            std::size_t row=0; std::uint64_t next=0;
            if (!it->second.owner->append_i64_pair_if_generation(generation,expected_row,first,second,row,next))
                return InvertedOwnerLeaseAbiStatusV1::StaleGeneration;
            *row_out=static_cast<std::uint64_t>(row); *generation_out=next;
            return InvertedOwnerLeaseAbiStatusV1::Ok;
        } catch (const std::overflow_error&) { return InvertedOwnerLeaseAbiStatusV1::Exhausted; }
        catch (const std::logic_error&) { return InvertedOwnerLeaseAbiStatusV1::AccessDenied; }
        catch (...) { return InvertedOwnerLeaseAbiStatusV1::InternalError; }
    }

    InvertedOwnerLeaseAbiStatusV1 acquire(
            OwnerHandle owner_handle,
            std::uint64_t row,
            const char* field_name,
            std::uint32_t mode, // 0 = read, 1 = write
            std::uint64_t expected_generation,
            LeaseToken* lease_out,
            const void** read_cell_out,
            void** write_cell_out,
            std::uint64_t* cell_width_out,
            std::uint64_t* allocation_extent_out,
            std::uint64_t* generation_out, bool require_bound_domain = false) noexcept {
        if (lease_out) *lease_out = 0;
        if (read_cell_out) *read_cell_out = nullptr;
        if (write_cell_out) *write_cell_out = nullptr;
        if (cell_width_out) *cell_width_out = 0;
        if (allocation_extent_out) *allocation_extent_out = 0;
        if (generation_out) *generation_out = 0;

        if (owner_handle == 0 || !lease_out || !cell_width_out ||
            !allocation_extent_out || !generation_out ||
            (mode == 0 ? (!read_cell_out || write_cell_out != nullptr)
                       : mode == 1 ? (!write_cell_out || read_cell_out != nullptr)
                                   : true)) {
            return InvertedOwnerLeaseAbiStatusV1::InvalidArgument;
        }

        if (require_bound_domain && !has_bound_domain())
            return InvertedOwnerLeaseAbiStatusV1::AccessDenied;

        std::string_view field;
        if (!valid_field_name(field_name, field))
            return InvertedOwnerLeaseAbiStatusV1::InvalidArgument;

        if (row > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()))
            return InvertedOwnerLeaseAbiStatusV1::AccessDenied;

        try {
            // Keep registration and admission atomic with respect to
            // unregister_owner. The owner itself separately serializes its
            // generation, bounds and reader/writer state.
            std::lock_guard<std::mutex> lock(mutex_);
            if (!domain_active_locked()) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            const auto found = owners_.find(owner_handle);
            if (found == owners_.end())
                return InvertedOwnerLeaseAbiStatusV1::UnknownOwner;
            if (found->second.domain != current_domain_)
                return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            const auto& owner = found->second.owner;
            if (!owner) return InvertedOwnerLeaseAbiStatusV1::UnknownOwner;
            const auto visible_owner_id = owner->owner_id();
            // The registry entry still exists, but direct close revoked admission.
            if (visible_owner_id == 0) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            if (visible_owner_id != owner_handle)
                return InvertedOwnerLeaseAbiStatusV1::UnknownOwner;
            if (owner->generation() != expected_generation)
                return InvertedOwnerLeaseAbiStatusV1::StaleGeneration;

            auto lease = owner->issue(
                static_cast<std::size_t>(row), field,
                mode == 0 ? InvertedOwnerAccessKindV1::Read
                          : InvertedOwnerAccessKindV1::Write);
            if (lease.generation() != expected_generation)
                return InvertedOwnerLeaseAbiStatusV1::StaleGeneration;

            const auto width = lease.width();
            const auto extent = lease.extent();
            if (width == 0 || lease.offset() > extent ||
                width > extent - lease.offset())
                return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
            const void* read_cell = nullptr;
            void* write_cell = nullptr;
            if (mode == 0) read_cell = lease.read_cell();
            else write_cell = lease.write_cell();

            LeaseToken token = 0;
            if (!owner_lease_detail::issue_identity(next_lease_, token))
                return InvertedOwnerLeaseAbiStatusV1::Exhausted;
            const auto inserted = leases_.emplace(token, ActiveLease{std::move(lease), std::this_thread::get_id(), current_domain_, current_scope_token_, owner_handle}).second;
            if (!inserted) return InvertedOwnerLeaseAbiStatusV1::InternalError;

            *lease_out = token;
            if (read_cell_out) *read_cell_out = read_cell;
            if (write_cell_out) *write_cell_out = write_cell;
            *cell_width_out = static_cast<std::uint64_t>(width);
            *allocation_extent_out = static_cast<std::uint64_t>(extent);
            *generation_out = expected_generation;
            return InvertedOwnerLeaseAbiStatusV1::Ok;
        } catch (const std::out_of_range&) {
            return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        } catch (const std::logic_error&) {
            return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        } catch (...) {
            return InvertedOwnerLeaseAbiStatusV1::InternalError;
        }
    }

    InvertedOwnerLeaseAbiStatusV1 release(LeaseToken token) noexcept {
        if (token == 0) return InvertedOwnerLeaseAbiStatusV1::InvalidArgument;
        if (!scope_matches_runtime()) return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = leases_.find(token);
        if (found == leases_.end())
            return InvertedOwnerLeaseAbiStatusV1::UnknownLease;
        if (found->second.execution_thread != std::this_thread::get_id() ||
            found->second.domain != current_domain_ ||
            found->second.execution_scope_token != current_scope_token_)
            return InvertedOwnerLeaseAbiStatusV1::AccessDenied;
        leases_.erase(found);
        return InvertedOwnerLeaseAbiStatusV1::Ok;
    }

    std::size_t active_lease_count() const noexcept {
        std::lock_guard<std::mutex> lock(mutex_);
        return leases_.size();
    }
    bool current_scope_has_no_leases() const noexcept {
        if (!scope_matches_runtime()) return false;
        if (current_scope_token_ == 0) return true;
        std::lock_guard<std::mutex> lock(mutex_);
        return !has_scope_leases_locked(current_scope_token_);
    }
};

// A process has one registry for the generated LLVM runtime ABI. Tests may
// instantiate an isolated registry directly to avoid global cross-test state.
inline InvertedPhysicalOwnerRuntimeV1& inverted_physical_owner_runtime_v1() {
    static InvertedPhysicalOwnerRuntimeV1 runtime;
    return runtime;
}

} // namespace oreslang::dop::mir

// These functions are intended to be declared as external LLVM runtime calls.
// Read and write entrypoints have different pointer types so a read lease does
// not expose a mutable cell pointer to C++ callers.
extern "C" inline std::int32_t atto_inverted_owner_acquire_read_v1(
        std::uint64_t owner, std::uint64_t row, const char* field,
        std::uint64_t expected_generation, std::uint64_t* lease_token,
        const void** cell, std::uint64_t* cell_width,
        std::uint64_t* allocation_extent, std::uint64_t* generation) noexcept {
    return static_cast<std::int32_t>(
        oreslang::dop::mir::inverted_physical_owner_runtime_v1().acquire(
            owner, row, field, 0, expected_generation, lease_token, cell, nullptr,
            cell_width, allocation_extent, generation, true));
}

extern "C" inline std::int32_t atto_inverted_owner_acquire_write_v1(
        std::uint64_t owner, std::uint64_t row, const char* field,
        std::uint64_t expected_generation, std::uint64_t* lease_token,
        void** cell, std::uint64_t* cell_width,
        std::uint64_t* allocation_extent, std::uint64_t* generation) noexcept {
    return static_cast<std::int32_t>(
        oreslang::dop::mir::inverted_physical_owner_runtime_v1().acquire(
            owner, row, field, 1, expected_generation, lease_token, nullptr, cell,
            cell_width, allocation_extent, generation, true));
}

extern "C" inline std::int32_t atto_inverted_owner_append_row_v1(
        std::uint64_t owner, std::uint64_t expected_generation,
        std::uint64_t* row, std::uint64_t* generation) noexcept {
    return static_cast<std::int32_t>(
        oreslang::dop::mir::inverted_physical_owner_runtime_v1().append_row(
            owner, expected_generation, row, generation, true));
}

extern "C" inline std::int32_t atto_inverted_owner_release_v1(
        std::uint64_t lease_token) noexcept {
    if (!oreslang::dop::mir::InvertedPhysicalOwnerRuntimeV1::has_bound_domain())
        return static_cast<std::int32_t>(oreslang::dop::mir::InvertedOwnerLeaseAbiStatusV1::AccessDenied);
    return static_cast<std::int32_t>(
        oreslang::dop::mir::inverted_physical_owner_runtime_v1().release(lease_token));
}

extern "C" inline std::int32_t atto_inverted_owner_validate_i64_pair_v1(
        std::uint64_t owner, std::uint64_t generation, const char* nominal,
        const char* first, const char* second, std::uint32_t flags,
        std::uint64_t capacity) noexcept {
    return static_cast<std::int32_t>(oreslang::dop::mir::inverted_physical_owner_runtime_v1()
        .validate_empty_i64_pair(owner,generation,nominal,first,second,flags,capacity));
}
extern "C" inline std::int32_t atto_inverted_owner_append_i64_pair_v1(
        std::uint64_t owner, std::uint64_t generation, std::uint64_t row,
        std::int64_t first, std::int64_t second, std::uint64_t* row_out,
        std::uint64_t* generation_out) noexcept {
    return static_cast<std::int32_t>(oreslang::dop::mir::inverted_physical_owner_runtime_v1()
        .append_i64_pair(owner,generation,row,first,second,row_out,generation_out));
}
