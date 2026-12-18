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

#include <array>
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
    ActorRestarted,    // this turn failed. The actor restarted from its stored state and goes on
    ActorTerminated,   // the actor spent its restart budget and has ended; the rest of the VM goes on
    PipelineAborted,   // queued for an actor upstream of one that ended: its pipeline stopped
    IncompatibleCode   // an upgrade would change the memory layout of a kind this VM already has
    ConfidentialComputeUnavailable // no verified hardware-TEE attestation provider; never downgrade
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
    std::uint32_t max_parallel_turns = 4;  // carriers one tenant can hold at once
    std::uint32_t max_payload_bytes = 64 * 1024;
    std::uint32_t max_reply_bytes = 64 * 1024;
    std::uint32_t turn_deadline_ms = 1000; // CPU time of one turn, with a wall-clock backstop
    std::uint64_t cpu_budget_ms = 0;       // cumulative turn time, 0 = unlimited
    // Restarts one actor may have in the window. One more failure ends that actor for good, and
    // the rest of the VM goes on. A crash loop has to end somewhere, and stored state can be its cause.
    std::uint32_t restart_budget = 3;          // at most 65535
    std::uint32_t restart_window_ms = 10000;   // 1 ms to 1 day
    std::uint32_t restart_backoff_ms = 10;     // before the next turn, doubling, capped by the window
};

struct VmSpec {
    std::string tenant_id; // [A-Za-z0-9_.-]{1,128}, not "." or ".."
    const OresVmGuestModule* module = nullptr; // must outlive the VM; no writable globals
    std::shared_ptr<const void> module_owner;  // released after the VM retires
    VmLimits limits;
    // Host-requested confidentiality, not a guest capability or TEE claim.
    // Until a verified TEE/attestation/key-release provider is integrated,
    // TenantVmHost::open must deny this before allocating or publishing a VM.
    bool require_confidential_compute = false;
};

struct HostLimits {
    std::uint32_t max_vms = 1000;
    std::uint32_t carriers = 8;
    std::uint64_t max_admitted_heap_bytes = std::uint64_t{1} << 40;
    std::size_t carrier_stack_bytes = std::size_t{8} << 20; // at least 512 KiB; host calls reserve 256 KiB of it
    std::uint64_t max_queued_bytes = std::uint64_t{4} << 30; // mail across all VMs
    // A fault outside any cage means the boundary itself failed: lowered code broke the
    // addressing rule, so memory safety of every tenant is in doubt. Stop rather than continue.
    bool abort_on_wild_access = false;
};

// Published only after the cage is unmapped and no carrier can be inside this VM.
struct VmTerminal {
    Phase phase = Phase::Failed;
    FailReason reason = FailReason::None;
    std::uint64_t generation = 0;
    std::uint64_t fault_offset = 0; // within the cage, when reason == MemoryFault
    // A VM can stop cleanly after some of its turns failed. These keep that from looking like a clean run.
    std::uint64_t actor_restarts = 0;
    std::uint64_t mail_lost = 0; // restarts whose failed turn had no caller to tell
    std::uint64_t actors_terminated = 0; // spent their restart budget
    std::uint64_t mail_abandoned = 0;    // queued for an actor that then ended this way
    std::uint64_t pipelines_aborted = 0; // a stage ended, so the stages feeding it stopped
    std::uint64_t actors_aborted = 0;    // those upstream stages
    std::string detail;
};

struct VmSnapshot {
    Status status = Status::StaleHandle;
    Phase phase = Phase::Failed;
    std::uint64_t generation = 0;
    std::uint64_t committed_bytes = 0;
    std::uint64_t used_bytes = 0;
    std::uint64_t turns = 0;
    std::uint64_t cpu_ns = 0;
    std::size_t live_actors = 0;
    std::size_t inflight = 0;
    std::uint64_t actor_restarts = 0;
    std::uint64_t mail_lost = 0;
    std::uint64_t actors_terminated = 0;
    std::uint64_t mail_abandoned = 0;
    std::uint64_t pipelines_aborted = 0;
    std::uint64_t actors_aborted = 0;
    std::uint64_t code_version = 0;     // 1 at open, +1 per accepted upgrade
    std::size_t actors_on_old_code = 0; // live actors still in a turn that started before the upgrade
    bool tracing = false;
    std::uint64_t spans_recorded = 0;
    std::uint64_t spans_dropped = 0;  // the buffer was full
    std::size_t spans_buffered = 0;
};

struct VmUpgradeResult { Status status = Status::HostClosed; std::uint64_t code_version = 0; };

// W3C trace context, carried in the host-side envelope of actor mail. Guests never see it, so a tenant
// cannot read or forge it, and it is correlation only: it never carries identity or authority.
struct TraceContext {
    std::array<std::uint8_t, 16> trace_id{};
    std::array<std::uint8_t, 8> span_id{};
    bool sampled = false;
};
// `00-<32 hex>-<16 hex>-<2 hex>`, lowercase, neither id all zero. Anything else is refused.
bool parse_traceparent(const std::string& header, TraceContext& out);
std::string format_traceparent(const TraceContext& context);

// One actor turn, recorded only while tracing is on for its VM.
struct SpanRecord {
    std::array<std::uint8_t, 16> trace_id{};
    std::array<std::uint8_t, 8> span_id{};
    std::array<std::uint8_t, 8> parent_span_id{};
    bool has_parent = false;
    std::uint64_t actor_ref = 0;
    std::uint32_t kind = 0;
    std::uint64_t code_version = 0; // which code the turn ran on, so spans show an upgrade
    std::uint64_t start_unix_ns = 0;
    std::uint64_t end_unix_ns = 0;
    Status status = Status::Ok;
    FailReason failure = FailReason::None;
};

// Per VM, switchable while it runs. Off costs one relaxed load per turn. Spans go to a bounded buffer
// that drops and counts when full; it never blocks a turn or grows.
struct TraceSettings {
    bool enabled = false;
    std::uint32_t buffer_spans = 4096; // 1..1,048,576
};

struct TurnResult {
    Status status = Status::HostClosed;
    std::int64_t guest_code = 0;
    FailReason failure = FailReason::None; // what ended the turn, when status is ActorRestarted
    std::vector<std::uint8_t> payload;
};

class TenantVmHost;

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
    std::shared_ptr<const void> root_;
    std::weak_ptr<void> vm_;
    std::uint64_t generation_ = 0;
    std::uint64_t ref_ = 0;
public:
    std::uint64_t ref() const noexcept { return ref_; }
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

    VmOpenResult open(VmSpec spec);
    VmSpawnResult spawn_actor(const VmHandle& vm, std::uint32_t kind);
    // Never blocks. Exactly one terminal result is delivered per admitted call.
    std::future<TurnResult> call(const VmActor& actor, std::vector<std::uint8_t> payload);
    // The same, as a child of `parent` (for example from an incoming traceparent). Mail the turn sends
    // carries the turn's own span as its parent, so a pipeline of actors becomes one trace.
    std::future<TurnResult> call(const VmActor& actor, std::vector<std::uint8_t> payload, const TraceContext& parent);
    // Queued mail still runs; then the actor's memory is scrubbed and its slot reusable.
    Status stop_actor(const VmActor& actor);

    // Hot upgrade: replaces this VM's guest code while it runs, without losing actor state. Used for
    // new code versions and for instrumented (tracing) builds of the same code, and back again.
    //  - Every kind the VM already has must keep its memory layout; new kinds may be appended.
    //  - Each actor's region (state and heap) and stored state are kept. Its instance memory, which
    //    lowered code fills with Wasm globals and function tables, is cleared at the switch, so the
    //    new code re-creates it and resumes from stored state, as after a restart.
    //  - Idle actors switch at once. An actor in a turn finishes that turn on the old code and
    //    switches when it ends. The old code (and module_owner) is released when no actor uses it.
    // Which artifact to install is the caller's decision: like open, this checks layout, not provenance.
    VmUpgradeResult upgrade(const VmHandle& vm, const OresVmGuestModule* module,
                            std::shared_ptr<const void> module_owner);

    Status set_tracing(const VmHandle& vm, TraceSettings settings);
    // Oldest first. The exporter calls this off the execution path.
    std::vector<SpanRecord> drain_spans(const VmHandle& vm, std::size_t max);
    // Queued mail still runs; then the actor's memory is scrubbed and its slot reusable.
    Status stop_actor(const VmActor& actor);
    // Trusted host registration only. The caller must already own a six-layer
    // signed-admitted broker/service bound to this actor incarnation.
    // No FS callbacks are made available to ABI-v4 or ABI-v5 guest code.
    Status bind_actor_fs_lifecycle(const VmActor& actor,
                                   const HostFsLifecycleBinding& binding);

    Status begin_shutdown(const VmHandle& vm);
    Status kill(const VmHandle& vm);
    // Safe on stale handles. Resolves only after physical retirement.
    VmTerminal wait_closed(const VmHandle& vm) const;
    VmSnapshot snapshot(const VmHandle& vm) const;
    HostStats stats() const;

private:
    struct Core;
    std::shared_ptr<Core> core_;
};

} // namespace oreslang::runtime::vm
