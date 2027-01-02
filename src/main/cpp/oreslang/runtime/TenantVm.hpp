#pragma once
// In-process tenant VMs: one OS process hosting up to 1000 tenants, one VM per tenant,
// each with its own actors. This is the LLVM counterpart of one Graal isolate per tenant.
//
//   TenantVmHost (one per OS process)
//     carrier pool: a fixed set of OS threads shared by every VM, fair between tenants
//     +- VM "acme"  : cage (private 4 GiB window + guard), actors, generation
//     +- VM "globex": cage, actors, generation
//
// What a VM gives a tenant:
//  - Heap: a private address-space cage. Guest code addresses it by offset (see the ABI).
//  - Faults: a fault proven confined to one actor restarts that actor from its stored state, with its
//    queued mail kept. Any other fault ends that VM. The carrier thread and every other VM go on.
//  - Termination: a VM can be killed while spinning, with no cooperation from guest code,
//    by interrupting its carriers. All its memory is discarded, so nothing needs unwinding.
//  - Quotas: memory, actors, mailboxes, queued mail bytes, per-turn deadline, cumulative CPU.
//  - Fairness: carriers go to the ready VM that has used the least CPU, however its turns are sized.
//
// What it does not give: protection from code that breaks the ABI's addressing rule, or
// from a bug in this runtime. Both share one address space with every tenant, by design.
#include "oreslang/runtime/TenantVmGuestAbi.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <vector>

namespace oreslang::runtime::vm {

enum class Status {
    Ok,
    InvalidArgument,
    DuplicateTenant,
    TenantQuota,
    HeapQuota,
    OutOfAddressSpace,
    StaleHandle,
    ForeignHandle,
    NotRunning,
    Busy,
    PayloadTooLarge,
    ActorQuota,
    UnknownActor,
    ActorStopping,
    MailboxFull,
    HeapBudget,
    BadKind,
    GuestError,
    ReplyTooLarge,
    TenantFailed,
    HostClosed,
    SignalHandlerLost, // another component replaced our fault handler, so a guest fault would be fatal
    ActorRestarted,    // this turn, or one running beside it, failed. The actor restarted from its stored state and goes on
    ActorTerminated,   // the actor spent its restart budget and has ended; the rest of the VM goes on
    ConfidentialComputeUnavailable, // no verified hardware-TEE attestation provider; never downgrade
    // Reasons to refuse an upgrade. Nothing has changed then.
    NoContract,       // one of the two versions does not say what its actors take and keep
    InterfaceChanged, // a kind is started with something else, has another number, or is gone while an actor needs it. To a
                      // message: after an upgrade, or while one waits for old mail, the actor does not take it any more
    StateChanged      // a live actor keeps its state in another form than the new version reads, and no block leads there
};
const char* to_string(Status status) noexcept;

enum class Phase { Running, Quiescing, Stopped, Failed };

enum class FailReason {
    None,
    MemoryFault,   // access to an unmapped part of its own cage
    WildAccess,    // faulted outside its cage: the guest broke the addressing rule
    StackOverflow,
    Trap,          // illegal instruction, explicit trap, arithmetic fault
    TurnDeadline,
    CpuBudget,
    HostKill,
    HostClosed
};
const char* to_string(FailReason reason) noexcept;

struct VmLimits {
    std::uint64_t heap_bytes = std::uint64_t{64} << 20; // committed cage memory
    std::uint32_t max_actors = 4096;
    std::uint32_t mailbox_capacity = 64;   // per actor
    std::uint32_t max_inflight = 65536;    // mail queued across this VM
    std::uint64_t max_queued_bytes = std::uint64_t{16} << 20; // host memory that mail may hold for this VM
    std::uint32_t max_parallel_turns = 4;  // carriers one tenant, or one concurrent actor, can hold at once
    std::uint32_t max_payload_bytes = 64 * 1024;
    std::uint32_t max_reply_bytes = 64 * 1024;
    std::uint32_t turn_deadline_ms = 1000; // CPU time of one turn, with a wall-clock backstop
    std::uint64_t cpu_budget_ms = 0;       // cumulative turn time, 0 = unlimited
    // Restarts one actor may have in the window. One more failure ends that actor for good, and
    // the rest of the VM goes on. A crash loop has to end somewhere, and stored state can be its cause.
    std::uint32_t restart_budget = 3;
    std::uint32_t restart_window_ms = 10000;
    std::uint32_t restart_backoff_ms = 10; // before the next turn, doubling with each failure in the window
    // Stack of one turn, host calls included, which reserve 256 KiB of it. A turn that needs more ends with StackOverflow, at
    // the same depth on every carrier and every host. At least 320 KiB, and somewhat less than carrier_stack_bytes. With 0 a
    // turn gets what its carrier has.
    std::uint32_t actor_stack_bytes = 0;
};

struct VmSpec {
    std::string tenant_id; // [A-Za-z0-9_.-]{1,128}, not "." or ".."
    const OresVmGuestModule* module = nullptr; // must outlive the VM; no writable globals
    std::shared_ptr<const void> module_owner;  // released after the VM retires, or after an upgrade
    const AttoVmGuestContract* contract = nullptr; // from the same library. Without it the VM cannot be upgraded.
    VmLimits limits;
    // Host-requested confidentiality, not a guest capability or TEE claim.
    // Until a verified TEE/attestation/key-release provider is integrated,
    // TenantVmHost::open must deny this before allocating or publishing a VM.
    bool require_confidential_compute = false;
};

// Whether another hardware thread of the same core can run something while a guest runs. TenantVmCoreScheduling.hpp explains.
enum class CoreScheduling : std::int32_t {
    Off = 0,         // not asked for
    Active = 1,      // nothing runs beside a guest
    NotNeeded = 2,   // this machine shows no core with two hardware threads
    Unavailable = 3, // it can happen, and the system cannot prevent it
};
enum class CoreSchedulingMode : std::int32_t { Off = 0, IfPossible = 1, Required = 2 };

// Whether a processor forgets what it learned about branches between two tenants. TenantVmPredictorFlush.hpp explains.
enum class PredictorFlushing : std::int32_t {
    Off = 0,         // not asked for
    Active = 1,      // before a carrier runs another tenant than the one before
    Unavailable = 3, // no kernel module, no permission, or fewer free cores than carriers
};
enum class PredictorFlushMode : std::int32_t { Off = 0, IfPossible = 1, Required = 2 };

struct HostLimits {
    std::uint32_t max_vms = 1000;
    std::uint32_t carriers = 8;
    std::uint64_t max_admitted_heap_bytes = std::uint64_t{1} << 40;
    std::size_t carrier_stack_bytes = std::size_t{8} << 20; // at least 512 KiB; host calls reserve 256 KiB of it
    std::uint64_t max_queued_bytes = std::uint64_t{4} << 30; // mail across all VMs
    // A fault outside any cage means the boundary itself failed: lowered code broke the
    // addressing rule, so memory safety of every tenant is in doubt. Stop rather than continue.
    bool abort_on_wild_access = false;
    // With Required there is no host if the result would be Unavailable.
    CoreSchedulingMode core_scheduling = CoreSchedulingMode::Off;
    // The same. While it is active, each carrier has a core of its own.
    PredictorFlushMode predictor_flush = PredictorFlushMode::Off;
    const char* predictor_flush_device = "/dev/atto_predictor_flush"; // another one is for tests
};

// Published only after the cage is unmapped and no carrier can be inside this VM.
struct VmTerminal {
    Phase phase = Phase::Failed;
    FailReason reason = FailReason::None;
    std::uint64_t generation = 0;
    std::uint64_t fault_offset = 0; // within the cage, when reason == MemoryFault
    // A VM can stop cleanly after some of its turns failed. These keep that from looking like a clean run.
    std::uint64_t actor_restarts = 0;
    std::uint64_t mail_lost = 0; // turns ended by a restart that had no caller to tell
    std::uint64_t actors_terminated = 0; // spent their restart budget
    std::uint64_t mail_abandoned = 0;    // queued for an actor that then ended this way
    std::uint64_t turns = 0;
    std::uint64_t good_turns = 0; // that ended with Status::Ok
    std::uint64_t cpu_ns = 0;
    std::string detail;
};

struct VmSnapshot {
    Status status = Status::StaleHandle;
    Phase phase = Phase::Failed;
    std::uint64_t generation = 0;
    std::uint64_t committed_bytes = 0;
    std::uint64_t used_bytes = 0;
    std::uint64_t turns = 0;
    std::uint64_t good_turns = 0;
    std::uint64_t cpu_ns = 0;
    std::size_t live_actors = 0;
    std::size_t inflight = 0;
    std::size_t running = 0; // turns. With none of these and nothing in flight, it does nothing until somebody calls it
    std::uint64_t actor_restarts = 0;
    std::uint64_t mail_lost = 0;
    std::uint64_t actors_terminated = 0;
    std::uint64_t mail_abandoned = 0;
    std::uint64_t code_generation = 0; // 1 at first, and one more with each upgrade, also one back to older code
    bool upgrading = false;            // no turn starts at the moment
};

// Another version of a tenant's code, as load_guest_library returns it.
struct GuestVersion {
    const OresVmGuestModule* module = nullptr;
    std::shared_ptr<const void> module_owner;
    const AttoVmGuestContract* contract = nullptr;
};
struct VmUpgradeResult {
    Status status = Status::HostClosed;
    std::uint32_t kind = 0;            // the first one in the way, if status is InterfaceChanged, StateChanged or GuestError
    std::size_t switched = 0;          // actors that now run the new code
    std::size_t left = 0;              // actors without state to take over. They run the old code until they end.
    std::uint64_t code_generation = 0; // if status is Ok
    // The VM's totals at that moment, if status is Ok. What a later snapshot has more, the new code did.
    std::uint64_t good_turns = 0;
    std::uint64_t failures = 0; // actor_restarts and actors_terminated
};
// Whether a tenant on `from` can go on with `to`. Sets status and kind. If `to` lacks the last kinds of `from`, a tenant
// has to wait until it has no actor of those kinds, and none without state that runs code which can start one. Ok does not
// say that a block which rewrites a state will succeed: that is known only once it ran, and if it fails nothing has changed.
VmUpgradeResult check_upgrade(const GuestVersion& from, const GuestVersion& to);

struct TurnResult {
    Status status = Status::HostClosed;
    std::int64_t guest_code = 0;
    FailReason failure = FailReason::None; // what ended the turn, when status is ActorRestarted
    std::vector<std::uint8_t> payload;
};

// Hears how one turn ended, exactly once. This runs on a carrier, which also runs guests, with none of the host's
// locks held. So it must not block, and must not enter another language's runtime.
class TurnListener {
public:
    virtual ~TurnListener() = default;
    virtual void done(TurnResult result) noexcept = 0;
};

class TenantVmHost;
class ServiceMail;

// Opaque authority for one VM incarnation, rejected by identity if stale or foreign.
class VmHandle {
    friend class TenantVmHost;
    std::shared_ptr<const void> root_;
    std::weak_ptr<void> vm_;
    std::uint64_t generation_ = 0;
    std::shared_future<VmTerminal> closed_;
public:
    std::uint64_t generation() const noexcept { return generation_; }
};

class VmActor {
    friend class TenantVmHost;
    friend class ServiceQueue;
    friend class ServiceMail;
    std::shared_ptr<const void> root_;
    std::weak_ptr<void> vm_;
    std::uint64_t generation_ = 0;
    std::uint64_t ref_ = 0;
public:
    std::uint64_t ref() const noexcept { return ref_; }
    std::uint64_t guest_ref() const noexcept { return ref_ | std::uint64_t{1} << 63; } // what a guest's own spawn returns
};

// What guests sent to host services, until a host thread takes it. Any number of threads may take from one queue, and
// one queue may serve any number of services and tenants.
class ServiceQueue {
    friend class TenantVmHost;
public:
    struct Impl;
    ServiceQueue();
    ~ServiceQueue(); // as close()
    ServiceQueue(const ServiceQueue&) = delete;
    ServiceQueue& operator=(const ServiceQueue&) = delete;
    // Blocks until there is a message. False only once the queue is closed.
    bool take(ServiceMail& out);
    // Wakes every thread in take(). What nobody took stays with its tenant, until that is killed.
    void close();
private:
    std::shared_ptr<Impl> impl_;
};

// One message for a host service. It counts against its tenant's limits until it is finished, so a tenant cannot have more
// requests under way than its mailbox allows, and a tenant that shuts down waits for this.
class ServiceMail {
    friend class ServiceQueue;
    friend class TenantVmHost;
    std::shared_ptr<void> core_, vm_;
    std::uint64_t service_ = 0;
    std::size_t charged_ = 0;
public:
    std::uint64_t token = 0;       // the one given to spawn_service
    std::shared_ptr<void> context; // likewise
    VmActor sender;                // which guest actor sent it. The core says so, not the guest.
    std::uint32_t sender_kind = 0;
    std::vector<std::uint8_t> payload;

    ServiceMail() = default;
    ~ServiceMail() { finish(); }
    ServiceMail(ServiceMail&& other) noexcept { *this = std::move(other); }
    ServiceMail& operator=(ServiceMail&& other) noexcept;
    // Sends the answer and finishes the request, if the status is Ok. The answer takes over the request's place, so the
    // sender's full mailbox cannot refuse it, nor can a tenant that is shutting down. What can: a sender that is gone, an
    // answer that is too large for it, or one that is larger than the request while the tenant's mail is at its limit.
    Status answer(std::vector<std::uint8_t> bytes);
    void finish() noexcept; // without an answer. After either of them, neither does anything.
};

struct VmOpenResult { Status status = Status::HostClosed; VmHandle handle; };
struct VmSpawnResult { Status status = Status::HostClosed; VmActor actor; };

/* Trusted host-only bridge. These callbacks never enter a guest ABI. The
 * identity is assembled from the verified VmActor handle and live scheduler
 * state; the host supplies only a broker-authorized numeric tenant ID. The
 * service is externally owned and MUST outlive the VM's wait_closed() result.
 *
 * Both callbacks MUST be bounded, nonallocating and nonblocking: revocation
 * may execute on a scheduler carrier, with the VM mutex held. Never do
 * filesystem I/O, join a worker, wait on a condition variable or acquire an
 * I/O mutex from either callback. The verifier must compare the service's
 * immutable admitted owner, rather than trusting this numeric struct.
 *
 * Revocation failures mean a trusted-host security invariant broke, and
 * deliberately terminate the host process rather than reuse actor memory
 * while stale authority could survive. */
struct HostFsActorIdentity final {
    std::uint64_t tenant_id = 0;
    std::uint64_t tenant_generation = 0;
    std::uint64_t actor_ref = 0;
    std::uint64_t actor_incarnation = 0;
};
struct HostFsLifecycleBinding final {
    std::uint64_t trusted_tenant_id = 0;
    void* trusted_service = nullptr;
    bool (*matches)(void*, const HostFsActorIdentity&) noexcept = nullptr;
    bool (*revoke)(void*, const HostFsActorIdentity&) noexcept = nullptr;
};



struct HostStats {
    std::size_t live_vms = 0;
    std::uint64_t admitted_heap_bytes = 0;
    std::uint64_t traps_contained = 0;
    std::uint64_t kills_delivered = 0;
    std::uint64_t wild_accesses = 0;  // nonzero means a compiler-path bug, see HostLimits
    std::uint64_t queued_bytes = 0;
    std::uint64_t actor_restarts = 0;
};

class TenantVmHost final {
public:
    explicit TenantVmHost(HostLimits limits = {});
    // Kills every remaining VM and joins the carriers.
    ~TenantVmHost();
    TenantVmHost(const TenantVmHost&) = delete;
    TenantVmHost& operator=(const TenantVmHost&) = delete;

    CoreScheduling core_scheduling() const noexcept; // as it was when the carriers started
    PredictorFlushing predictor_flushing() const noexcept;
    std::uint64_t predictor_flushes() const noexcept; // so far, by all carriers

    VmOpenResult open(VmSpec spec);
    VmSpawnResult spawn_actor(const VmHandle& vm, std::uint32_t kind);
    // An actor of that kind to its senders, but the host does its work: none of its guest code runs, and its messages go to
    // `queue`. A guest can do nothing outside its VM except through the services that the host starts for it and tells it
    // about. Starting the same kind itself gives a guest an ordinary actor. Guests cannot stop a service.
    // `context` is for the host's own use. It is let go once the service has ended and no message of it is left, perhaps on
    // a carrier with a lock held, so its destructor must be short and must not call this host.
    // With `one_at_a_time` no message of it can be taken while another is open, so they are handled in the order they came,
    // as an actor would, and one service cannot hold more than one of the host's threads.
    VmSpawnResult spawn_service(const VmHandle& vm, std::uint32_t kind, const ServiceQueue& queue, std::uint64_t token,
                                std::shared_ptr<void> context = nullptr, bool one_at_a_time = false);
    // Never blocks. Exactly one terminal result is delivered per admitted call.
    std::future<TurnResult> call(const VmActor& actor, std::vector<std::uint8_t> payload);
    // The same without a future. Takes the listener only if the status is Ok. The turn may end before this returns.
    Status start(const VmActor& actor, std::vector<std::uint8_t> payload, std::unique_ptr<TurnListener>& listener);
    // Queued mail still runs; then the actor's memory is scrubbed and its slot reusable.
    Status stop_actor(const VmActor& actor);
    // Trusted host registration only. The caller must already own a six-layer
    // signed-admitted broker/service bound to this actor incarnation.
    // No FS callbacks are made available to ABI-v4 or ABI-v5 guest code.
    Status bind_actor_fs_lifecycle(const VmActor& actor,
                                   const HostFsLifecycleBinding& binding);

    // Hot upgrade: the actors of a running VM go on with another version of their code. They keep their references, their
    // queued mail and the state of their last turn, and no actor runs old code once another runs new code. Starting hooks do
    // not run again. It works on any actor whose kind has the same form of state in both versions, or whose code says how one
    // becomes the other. Then each state is rewritten on a copy, in a turn of its own, and if one of those fails the status is
    // GuestError. Going back to an earlier version is another upgrade.
    //
    // No new turn starts from here on, and the caller waits for those in progress. An actor with mail that only its old code
    // takes then handles its mail up to the last of that, and one with receives that wait for a service gets its answers, so
    // that they end on the old code. All this may take up to `patience`, or the status is Busy.
    // Meanwhile a message that `next` does not take is refused as InterfaceChanged, and one that only `next` takes as MailboxFull.
    // Other tenants do not wait. Whenever the status is not Ok, the VM goes on as before, and `next` is let go.
    // Not for a TurnListener, which runs on a carrier: that is refused. A caller admits `next` as it did the first version.
    VmUpgradeResult upgrade(const VmHandle& vm, GuestVersion next, std::chrono::milliseconds patience);

    Status begin_shutdown(const VmHandle& vm);
    Status kill(const VmHandle& vm);
    // Safe on stale handles. Resolves only after physical retirement.
    VmTerminal wait_closed(const VmHandle& vm) const;
    VmSnapshot snapshot(const VmHandle& vm) const;
    HostStats stats() const;

private:
    friend class ServiceQueue;
    friend class ServiceMail;
    friend VmUpgradeResult check_upgrade(const GuestVersion&, const GuestVersion&);
    struct Core;
    std::shared_ptr<Core> core_;
};

} // namespace oreslang::runtime::vm
