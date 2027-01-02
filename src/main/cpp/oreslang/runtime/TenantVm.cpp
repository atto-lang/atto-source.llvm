#include "oreslang/runtime/TenantVm.hpp"
#include "oreslang/runtime/TenantVmCoreScheduling.hpp"
#include "oreslang/runtime/TenantVmPredictorFlush.hpp"
#include "oreslang/runtime/TenantVmCpuAccounting.hpp"
#include "oreslang/runtime/TenantVmRestartBackoff.hpp"
#include "oreslang/runtime/ActorSlabHeap32.hpp"
#include "oreslang/runtime/TenantVmFsTurnAuth.hpp"
#include "oreslang/runtime/TenantVmSpeculation.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <csignal>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <pthread.h>
#include <stdexcept>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <unordered_map>
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_act.h>
#endif

#if defined(__SANITIZE_THREAD__)
#define ORES_VM_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define ORES_VM_TSAN 1
#endif
#endif
// ThreadSanitizer holds an asynchronous signal back until the thread's next intercepted call. Guest code that
// spins never makes one, so the signal that ends its turn would never arrive. On Linux a TSan build therefore
// installs the interrupt handler past TSan, and the handler jumps only out of guest code. Anywhere else it
// might interrupt TSan itself, so there it returns and the watchdog sends the signal again.
#if defined(ORES_VM_TSAN) && defined(__linux__)
#define ORES_VM_TSAN_INTERRUPTS 1
#if defined(__clang__)
#define ORES_VM_UNINSTRUMENTED __attribute__((noinline, disable_sanitizer_instrumentation))
#else
#define ORES_VM_UNINSTRUMENTED __attribute__((noinline, no_sanitize_thread))
#endif
extern "C" int __sigaction(int, const struct sigaction*, struct sigaction*) noexcept; // TSan wraps only sigaction
#endif

namespace oreslang::runtime::vm {

const char* to_string(Status s) noexcept {
    switch (s) {
        case Status::Ok: return "Ok";
        case Status::InvalidArgument: return "InvalidArgument";
        case Status::DuplicateTenant: return "DuplicateTenant";
        case Status::TenantQuota: return "TenantQuota";
        case Status::HeapQuota: return "HeapQuota";
        case Status::OutOfAddressSpace: return "OutOfAddressSpace";
        case Status::StaleHandle: return "StaleHandle";
        case Status::ForeignHandle: return "ForeignHandle";
        case Status::NotRunning: return "NotRunning";
        case Status::Busy: return "Busy";
        case Status::PayloadTooLarge: return "PayloadTooLarge";
        case Status::ActorQuota: return "ActorQuota";
        case Status::UnknownActor: return "UnknownActor";
        case Status::ActorStopping: return "ActorStopping";
        case Status::MailboxFull: return "MailboxFull";
        case Status::HeapBudget: return "HeapBudget";
        case Status::BadKind: return "BadKind";
        case Status::GuestError: return "GuestError";
        case Status::ReplyTooLarge: return "ReplyTooLarge";
        case Status::TenantFailed: return "TenantFailed";
        case Status::HostClosed: return "HostClosed";
        case Status::SignalHandlerLost: return "SignalHandlerLost";
        case Status::ActorRestarted: return "ActorRestarted";
        case Status::ActorTerminated: return "ActorTerminated";
        case Status::ConfidentialComputeUnavailable: return "ConfidentialComputeUnavailable";
        case Status::NoContract: return "NoContract";
        case Status::InterfaceChanged: return "InterfaceChanged";
        case Status::StateChanged: return "StateChanged";
    }
    return "Unknown";
}

const char* to_string(FailReason r) noexcept {
    switch (r) {
        case FailReason::None: return "None";
        case FailReason::MemoryFault: return "MemoryFault";
        case FailReason::WildAccess: return "WildAccess";
        case FailReason::StackOverflow: return "StackOverflow";
        case FailReason::Trap: return "Trap";
        case FailReason::TurnDeadline: return "TurnDeadline";
        case FailReason::CpuBudget: return "CpuBudget";
        case FailReason::HostKill: return "HostKill";
        case FailReason::HostClosed: return "HostClosed";
    }
    return "Unknown";
}

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint64_t kAddressableBytes = std::uint64_t{1} << 32;
// Window, then guard for the worst legal address: a base, an offset and a displacement, each
// below 4 GiB, plus the widest access, which can straddle the end. A store that straddles a
// page boundary can write its first part before faulting, so the guard must cover all of it.
constexpr std::uint64_t kCageBytes = kAddressableBytes * 3 + (std::uint64_t{1} << 16);
constexpr std::uint64_t kCommitStepBytes = std::uint64_t{1} << 20;
constexpr std::size_t kCarrierGuardBytes = std::size_t{1} << 20;
constexpr std::size_t kSignalStackBytes = std::size_t{64} << 10;
constexpr std::size_t kHostCallStackBytes = std::size_t{256} << 10; // malloc, locks, a first dynamic link
constexpr std::size_t kMinActorStackBytes = kHostCallStackBytes + (std::size_t{64} << 10);
constexpr std::size_t kTurnSetupStackBytes = std::size_t{32} << 10; // what carrier_main calls before a guest runs
constexpr std::uint32_t kAlignment = 16;
constexpr std::uint32_t kMaxActorBytes = std::uint32_t{1} << 30;
constexpr std::uint32_t kMaxInstanceBytes = std::uint32_t{1} << 20;
constexpr std::uint32_t kMaxGeneration = (std::uint32_t{1} << 31) - 1; // bit 63 of a ref marks guest refs
constexpr std::uint64_t kMailOverheadBytes = 256;
constexpr std::uint64_t kEveryActor = std::numeric_limits<std::uint64_t>::max(); // no ref has generation bits this high
constexpr std::uint64_t kWallBackstopFactor = 16; // a host that is this oversubscribed is not healthy
constexpr int kCarrierSpins = 200;
constexpr std::uint32_t kMaxLanes = 64; // one bit each in Actor::lanes_busy

inline void cpu_relax() {
#if defined(__aarch64__)
    __asm__ __volatile__("isb");
#elif defined(__x86_64__)
    __asm__ __volatile__("pause");
#endif
}
constexpr int kInterruptSignal = SIGURG;

std::uint64_t now_ns() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now().time_since_epoch()).count());
}

std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

bool valid_tenant_id(const std::string& id) {
    if (id.empty() || id.size() > 128 || id == "." || id == "..") return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '_' || c == '.' || c == '-';
    });
}

bool valid_module(const OresVmGuestModule* m) {
    if (!m || m->abi_version != ORES_VM_GUEST_ABI_VERSION || !m->kinds || m->kind_count == 0) return false;
    for (std::uint32_t i = 0; i < m->kind_count; ++i) {
        const OresVmGuestKind& k = m->kinds[i];
        const std::uint64_t total = std::uint64_t{k.state_bytes} + k.heap_bytes + k.scratch_bytes;
        if (!k.turn || k.scratch_bytes == 0 || total > kMaxActorBytes || k.instance_bytes > kMaxInstanceBytes ||
            k.stored_bytes > kMaxInstanceBytes ||
            (k.flags & ~std::uint32_t{ORES_VM_KIND_RESTARTABLE | ORES_VM_KIND_CONCURRENT | ORES_VM_KIND_COMMITS}) != 0) return false;
    }
    return true;
}

struct Mail {
    std::vector<std::uint8_t> bytes;
    std::unique_ptr<TurnListener> listener; // null for mail from a guest
    std::uint64_t target = 0;               // only while a turn holds it
    std::uint64_t sender = 0;               // only for mail from a guest, and only services are told
    std::uint32_t sender_kind = 0;
    bool answer = false;                    // from a service of the host, to a request of this actor
};

struct Vm;

// The host's side of an actor whose work the host does.
struct Service {
    std::shared_ptr<ServiceQueue::Impl> queue;
    std::weak_ptr<void> core;
    std::shared_ptr<const void> root;
    std::weak_ptr<Vm> vm;
    std::uint64_t vm_generation = 0;
    std::uint64_t ref = 0;
    std::uint64_t token = 0;
    std::shared_ptr<void> context;
    bool one_at_a_time = false;
    bool busy = false;      // it is one of those, and a message of it is open. Under Vm::mutex.
    OresVmGuestKind kind{}; // takes messages of the same size as the guest's kind, and needs no memory in the cage
    // Under the queue's mutex. Linked in place, because a guest's commit must be able to do it without allocating.
    bool waiting = false;
    std::shared_ptr<Service> next;
};

// What a turn of a committing kind has asked for and not committed yet. Its messages are charged and count as
// waiting in their mailbox, so that committing them cannot fail.
struct Held {
    std::list<Mail> sends;
    std::vector<std::uint64_t> spawned;
    std::vector<std::uint64_t> stops;
    bool empty() const { return sends.empty() && spawned.empty() && stops.empty(); }
};

struct Actor {
    const OresVmGuestKind* kind = nullptr;
    std::uint32_t kind_index = 0; // the same in every version of the module
    bool left_behind = false;     // it still runs the code of a version before the VM's. Under Vm::mutex.
    std::uint32_t left_kinds = 0; // if so, how many kinds that version has
    // The code was switched, so the region and the instance are still as the old code left them. Clearing them is left to
    // the next turn: a VM can have many actors with much memory, and most of them are idle. Written under Vm::mutex while no
    // turn runs, and by the only turn that runs.
    bool stale = false;
    std::uint32_t generation = 0; // bumped at every release, so stale refs never match
    std::uint64_t fs_incarnation = 1; // restart changes this even when actor ref remains
    HostFsLifecycleBinding fs_lifecycle{}; // trusted borrowed service, never guest-visible
    HostFsActorIdentity fs_bound_owner{};
    std::uint32_t region = 0;
    std::uint32_t region_bytes = 0;
    // Trusted bitmap metadata; allocated at actor spawn, never in guest cage.
    std::unique_ptr<ActorSlabHeap32> heap_allocator;
    std::mutex heap_mutex; // for concurrent kinds. Host calls cannot be interrupted, so a kill never leaves it held.
    std::unique_ptr<std::uint8_t[]> instance;   // outside the cage: instance_bytes, then stored_bytes
    std::deque<std::uint64_t> recent_failures_ns; // within the restart window, so at most budget + 1
    std::uint64_t backoff_until_ns = 0;           // not schedulable until the watchdog clears this
    std::uint32_t terminated_generation = std::numeric_limits<std::uint32_t>::max();
    std::list<Mail> mailbox;       // a list, so that held messages move in without allocating
    std::size_t reserved = 0;      // places taken by messages that a turn still holds
    std::uint32_t waits = 0;       // receives that wait for an answer, as of the last commit. The guest's word.
    std::uint32_t waits_at = 0;    // where its code stores that, see AttoVmKindContract. 0: it has none that wait
    // While an upgrade waits for old work: how many messages at the front of the mailbox are still for the code that is
    // about to go. First old mail, up to the last message that the next version cannot read. Then answers to what waits.
    std::size_t due = 0;
    // Each turn in progress has a lane: its own input and output area. One lane unless the kind is concurrent.
    std::uint32_t lanes = 1;
    std::uint64_t lanes_busy = 0;
    std::uint32_t running = 0;
    // A turn failed and the actor must be reset, once every other turn has left it. Written under
    // Vm::mutex. A carrier entering a turn reads it without, as it does the VM's phase.
    std::atomic<bool> failed{false};
    std::shared_ptr<Service> service; // if set, no turn ever runs here
    bool ending = false; // the failure spent the restart budget
    FailReason failure = FailReason::None;
    std::vector<std::unique_ptr<TurnListener>> failed_turns; // told once the actor has been reset or ended
    bool live = false;
    bool queued = false;
    bool stopping = false;
    bool rewrites = false; // a room of Rewrites, not an actor: its turns only rewrite the state of one
};

// How the actors of one kind get from the code of a VM to another version.
struct Way {
    enum class Is { None, SameState, Rewrite } is = Is::None;
    const OresVmGuestKind* runs = nullptr; // whose code rewrites the state: the next version's, or the one that goes
    std::uint32_t migrate_at = 0;
    Mail input; // see AttoVmKindContract
};

// The states that an upgrade rewrites, each in a turn of its own on a copy. Nothing else of the VM runs. Under Vm::mutex.
struct Rewrites {
    struct One {
        std::uint32_t slot = 0;
        std::uint32_t generation = 0;
        std::uint32_t kind = 0;
        const Way* way = nullptr;
        std::unique_ptr<std::uint8_t[]> stored; // the old bytes until its turn has ended, then the new ones
    };
    std::vector<One> all; // in the order of their slots
    std::size_t next = 0;
    std::vector<std::unique_ptr<Actor>> rooms; // where the turns run
    std::vector<Actor*> idle;
    bool stopped = false;
    const One* failed = nullptr;

    bool waiting() const { return !stopped && next < all.size() && !idle.empty(); }
    bool running() const { return idle.size() != rooms.size(); }
    const One* of(std::uint32_t slot, std::uint32_t generation) const {
        const auto at = std::lower_bound(all.begin(), all.end(), slot, [](const One& one, std::uint32_t wanted) { return one.slot < wanted; });
        return at != all.end() && at->slot == slot && at->generation == generation ? &*at : nullptr;
    }
};

struct Vm {
    std::mutex mutex;
    VmSpec spec;
    bool has_contract = false; // and it is valid
    std::uint64_t generation = 0;
    std::uint8_t* cage = nullptr;
    std::atomic<int> phase{static_cast<int>(Phase::Running)};
    std::uint64_t committed = 0; // grows only, up to the heap limit
    std::uint64_t bump = 0;
    std::uint64_t used = 0;
    std::map<std::uint32_t, std::vector<std::uint32_t>> free_regions;
    std::vector<std::unique_ptr<Actor>> actors;
    std::vector<std::uint32_t> free_slots;
    std::size_t live_actors = 0;
    std::vector<std::uint64_t> services; // by kind, the last one started, as a guest's reference. 0 is none.
    std::deque<std::uint32_t> ready;
    std::size_t inflight = 0;
    std::uint64_t queued_bytes = 0;
    std::uint64_t instance_bytes = 0;
    std::atomic<std::uint64_t> vtime_ns{0}; // the CPU this VM has been charged, for fair scheduling
    std::uint64_t good_turns = 0;
    std::uint64_t actor_restarts = 0;
    std::uint64_t mail_lost = 0;
    std::uint64_t actors_terminated = 0;
    std::uint64_t mail_abandoned = 0;
    std::uint32_t running = 0;
    bool held = false;            // for an upgrade: no turn starts, except in actors with messages that are due
    std::size_t due = 0;          // of all actors. Those with some are at the front of `ready`.
    bool finishes_old = false;    // while an upgrade waits for old mail and for receives that wait
    std::size_t waiting = 0;      // then: actors that will switch and have receives that wait
    const AttoVmGuestContract* next = nullptr; // then, if the messages change: a send has to suit this version too
    Rewrites* rewrites = nullptr; // while an upgrade waits for them
    bool checks_mail = false;     // a version before had other messages, and code of it may still send them
    std::condition_variable idle; // while held, when the last turn has ended or the VM has
    std::uint64_t code_generation = 1;
    // Versions that still have actors. They stay for as long as the VM, so that no carrier ever unmaps code.
    std::vector<std::shared_ptr<const void>> old_code;
    bool enqueued = false;
    bool retired = false;
    std::uint64_t turns = 0;
    std::atomic<std::uint64_t> cpu_ns{0};
    VmTerminal terminal;
    std::promise<VmTerminal> closed_promise;
    std::shared_future<VmTerminal> closed;

    Phase current_phase() const { return static_cast<Phase>(phase.load(std::memory_order_seq_cst)); }
};

// One per carrier thread. Everything the signal handlers touch is here, and is either
// lock-free or written only by the owning thread.
struct Carrier {
    pthread_t thread{};
    bool started = false;
    std::uint32_t number = 0;
    std::promise<CoreScheduling> alone; // set before this carrier looks for work
    std::promise<bool> stays; // the same, on its processor. Only if the host flushes predictors
    std::uint64_t flushed_for = 0; // generation of the tenant that ran here last; 0 is none
    void* stack = nullptr;
    std::uint8_t* stack_guard_low = nullptr;
    void* signal_stack = nullptr;

    Held held; // of the turn in progress; touched by its own thread only

    // Odd while inside a turn. Interrupts name the sequence they target, so a late signal
    // can never abort the carrier's next turn, which may belong to another tenant.
    std::atomic<std::uint64_t> turn_seq{0};
    std::atomic<std::uint64_t> abort_seq{0};
    std::atomic<std::uint64_t> vm_generation{0};
    std::atomic<std::uint64_t> actor_ref{0};
    std::atomic<std::uint64_t> deadline_ms{0};
    std::atomic<std::uint64_t> started_ns{0};
    std::atomic<bool> restartable_turn{false};
    // Which turn the watchdog stopped for its deadline, as opposed to its VM having failed.
    std::atomic<std::uint64_t> deadline_abort_seq{0};

    // Written only by the watchdog.
    std::uint64_t watched_seq = 0;
    std::uint64_t watched_cpu_start_ns = 0;

    volatile std::sig_atomic_t in_guest = 0;
#if defined(ORES_VM_TSAN_INTERRUPTS)
    volatile std::sig_atomic_t in_guest_code = 0; // as in_guest, but never set while instrumented code runs
#endif
    sigjmp_buf resume;
    sigset_t signals{}; // this thread's mask outside a handler
    FailReason trap_reason = FailReason::None;
    std::uintptr_t fault_address = 0;
    bool trap_was_checked = false; // lowered code stopped itself, as opposed to a signal stopping it
    std::uint64_t current_seq = 0; // only this thread reads this

    // Host-call context for the current turn; only this thread reads these.
    void* core = nullptr; // TenantVmHost::Core
    const std::shared_ptr<Vm>* vm = nullptr;
    Actor* actor = nullptr;
    std::uint32_t actor_slot = 0;
    std::uint32_t lane = 0;
    internal::FsTurnAuth fs_turn{}; // host-only, never guest-visible
};

// Several threads may ask at once, about different turns. The newest turn wins, so that a request
// delayed since an earlier one cannot cancel it.
void request_abort(Carrier& c, std::uint64_t seq) {
    std::uint64_t current = c.abort_seq.load(std::memory_order_seq_cst);
    while (current < seq && !c.abort_seq.compare_exchange_weak(current, seq, std::memory_order_seq_cst)) {}
}

// Read in signal handlers, including on threads that never ran a turn. In a library that was
// dlopen'ed the default TLS model can call malloc on first touch, which a handler must not do.
#if defined(__linux__)
__attribute__((tls_model("initial-exec")))
#endif
thread_local Carrier* t_carrier = nullptr;

// On Darwin only the mask-saving form also restores the kernel's on-alt-stack state, which
// a recovery from a stack overflow depends on. Linux derives that state from the SP.
#if defined(__APPLE__)
#define ORES_VM_SETJMP(env) sigsetjmp(env, 1)
#else
#define ORES_VM_SETJMP(env) sigsetjmp(env, 0)
#endif

void init_signal_mask(Carrier& c) {
    pthread_sigmask(SIG_SETMASK, nullptr, &c.signals);
    for (int s : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP, kInterruptSignal}) sigdelset(&c.signals, s);
    pthread_sigmask(SIG_SETMASK, &c.signals, nullptr);
}

// Leaving a handler by a jump keeps everything blocked that was blocked while it ran.
void restore_signal_mask(const Carrier& c) {
#if !defined(__APPLE__)
    pthread_sigmask(SIG_SETMASK, &c.signals, nullptr);
#else
    (void)c; // sigsetjmp saved it
#endif
}

struct sigaction g_previous[64];

const int kFaultSignals[] = {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGTRAP};

void chain_previous(int signal, siginfo_t* info, void* context) {
    const struct sigaction& previous = g_previous[signal];
    // Darwin can retain SA_SIGINFO on a default disposition. The sentinel
    // takes precedence over the calling convention, or we call address zero
    // and fault recursively instead of handing the host fault back to the OS.
    if (previous.sa_handler == SIG_IGN) {
        return;
    } else if (previous.sa_handler == SIG_DFL) {
        if (signal != kInterruptSignal) ::signal(signal, SIG_DFL); // returning re-executes the fault, now fatal
    } else if (previous.sa_flags & SA_SIGINFO) {
        previous.sa_sigaction(signal, info, context);
    } else {
        previous.sa_handler(signal);
    }
}

// A fault while a carrier is executing guest code ends that VM. A fault anywhere else is a
// bug in the host, so it must stay fatal rather than be mistaken for a guest problem.
void on_fault(int signal, siginfo_t* info, void* context) {
    Carrier* c = t_carrier;
    if (c && c->in_guest) {
        c->in_guest = 0;
        c->fault_address = reinterpret_cast<std::uintptr_t>(info->si_addr);
        c->trap_reason = (signal == SIGSEGV || signal == SIGBUS) ? FailReason::WildAccess : FailReason::Trap;
        siglongjmp(c->resume, 1);
    }
    // Not ours. Runtimes in this process may rely on these signals (the CLR and JVM use SIGSEGV
    // for null checks), so hand over without giving up the handler for later guest faults.
    chain_previous(signal, info, context);
}

void on_interrupt(int signal, siginfo_t* info, void* context) {
    Carrier* c = t_carrier;
    if (!c) { // not a carrier: SIGURG may be meant for someone else in this process
        chain_previous(signal, info, context);
        return;
    }
    if (c->in_guest && c->abort_seq.load(std::memory_order_acquire) == c->turn_seq.load(std::memory_order_acquire)) {
        c->in_guest = 0;
        c->fault_address = 0;
        c->trap_reason = FailReason::HostKill;
        siglongjmp(c->resume, 1);
    }
}

// Calls function(context) with the stack pointer at `stack`, which has to be a multiple of 16 and below the current one, on
// the same stack. In assembly because nothing else can say where a frame goes: alloca may touch every page it skips.
extern "C" void atto_vm_call_lower(void (*function)(void*), void* context, void* stack) __attribute__((visibility("hidden")));
#if defined(__APPLE__)
#define ATTO_VM_ASM_NAME "_atto_vm_call_lower"
#define ATTO_VM_ASM_HIDDEN ".private_extern "
#else
#define ATTO_VM_ASM_NAME "atto_vm_call_lower"
#define ATTO_VM_ASM_HIDDEN ".hidden "
#endif
__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl " ATTO_VM_ASM_NAME "\n"
    ATTO_VM_ASM_HIDDEN ATTO_VM_ASM_NAME "\n"
#if !defined(__APPLE__)
    ".type " ATTO_VM_ASM_NAME ", %function\n"
#endif
    ATTO_VM_ASM_NAME ":\n"
    ".cfi_startproc\n"
#if defined(__x86_64__)
    "pushq %rbp\n"
    ".cfi_def_cfa_offset 16\n"
    ".cfi_offset %rbp, -16\n"
    "movq %rsp, %rbp\n"
    ".cfi_def_cfa_register %rbp\n"
    "movq %rdi, %rax\n"
    "movq %rsi, %rdi\n"
    "movq %rdx, %rsp\n"
    "callq *%rax\n"
    "movq %rbp, %rsp\n"
    "popq %rbp\n"
    ".cfi_def_cfa %rsp, 8\n"
    "retq\n"
#elif defined(__aarch64__)
    "stp x29, x30, [sp, #-16]!\n"
    ".cfi_def_cfa_offset 16\n"
    ".cfi_offset x29, -16\n"
    ".cfi_offset x30, -8\n"
    "mov x29, sp\n"
    ".cfi_def_cfa_register x29\n"
    "mov x9, x0\n"
    "mov x0, x1\n"
    "mov sp, x2\n"
    "blr x9\n"
    "mov sp, x29\n"
    ".cfi_def_cfa_register sp\n"
    "ldp x29, x30, [sp], #16\n"
    "ret\n"
#else
#error "TenantVm.cpp: write atto_vm_call_lower for this processor"
#endif
    ".cfi_endproc\n"
#if !defined(__APPLE__)
    ".size " ATTO_VM_ASM_NAME ", . - " ATTO_VM_ASM_NAME "\n"
#endif
);

#if defined(ORES_VM_TSAN_INTERRUPTS)
ORES_VM_UNINSTRUMENTED void on_interrupt_in_guest_code(int signal, siginfo_t* info, void* context) {
    if (t_carrier && t_carrier->in_guest_code) on_interrupt(signal, info, context);
}

ORES_VM_UNINSTRUMENTED std::int64_t run_guest_code(Carrier* c, const OresVmGuestKind* kind, const OresVmHostApi* api,
                                                   void* instance, std::uint8_t* cage, std::uint64_t self,
                                                   std::uint32_t state, std::uint32_t input, std::uint32_t input_length,
                                                   std::uint32_t output, std::uint32_t capacity) {
    c->in_guest_code = 1;
    const std::int64_t value = kind->turn(api, instance, cage, self, state, input, input_length, output, capacity);
    c->in_guest_code = 0;
    return value;
}

// What guests call instead of `Call`, so that in_guest_code is clear before any instrumented code runs.
template <auto Call> struct FromGuestCode;
template <typename R, typename... A, R (*Call)(A...)> struct FromGuestCode<Call> {
    ORES_VM_UNINSTRUMENTED static R call(A... args) {
        Carrier* c = t_carrier;
        if (!c) return Call(args...);
        const std::sig_atomic_t before = c->in_guest_code;
        c->in_guest_code = 0;
        if constexpr (std::is_void_v<R>) {
            Call(args...);
            c->in_guest_code = before;
        } else {
            const R result = Call(args...);
            c->in_guest_code = before;
            return result;
        }
    }
};
#define ORES_VM_HOST_CALL(function) (&FromGuestCode<(function)>::call)
#else
#define ORES_VM_HOST_CALL(function) (function)
#endif

void trap_from_guest() {
    Carrier* c = t_carrier;
    if (!c || !c->in_guest) std::abort(); // only lowered guest code may call this
    c->in_guest = 0;
    c->fault_address = 0;
    c->trap_reason = FailReason::Trap;
    c->trap_was_checked = true;
    siglongjmp(c->resume, 1);
}

// The handler we replace still runs, through chain_previous(), so it must get the conditions it asked
// for. The CLR blocks its GC suspend signal this way: that signal arriving while a fault is handled
// overflows the small stack that fault handlers run on.
void install_handler(int signal, void (*handler)(int, siginfo_t*, void*), int flags) {
    struct sigaction& previous = g_previous[signal];
    if (sigaction(signal, nullptr, &previous) != 0) std::abort();
    struct sigaction action {};
    action.sa_sigaction = handler;
    action.sa_mask = previous.sa_mask;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | flags | (previous.sa_flags & SA_NODEFER);
    if (sigaction(signal, &action, nullptr) != 0) std::abort();
}

void install_handlers_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        for (int s : kFaultSignals) install_handler(s, on_fault, 0);
#if defined(ORES_VM_TSAN_INTERRUPTS)
        struct sigaction action {};
        action.sa_sigaction = on_interrupt_in_guest_code;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
        if (__sigaction(kInterruptSignal, &action, nullptr) != 0) std::abort();
#else
        install_handler(kInterruptSignal, on_interrupt, SA_RESTART);
#endif
    });
}

bool handlers_are_ours() {
    for (int s : kFaultSignals) {
        struct sigaction current {};
        if (sigaction(s, nullptr, &current) != 0 || !(current.sa_flags & SA_SIGINFO) || current.sa_sigaction != on_fault)
            return false;
    }
    return true;
}

// CPU this thread has used. Sampled by the watchdog, so a turn pays nothing for it.
bool thread_cpu_ns(pthread_t thread, std::uint64_t& out) {
#if defined(__APPLE__)
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(thread), THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS)
        return false;
    out = (std::uint64_t{static_cast<std::uint32_t>(info.user_time.seconds)} + static_cast<std::uint32_t>(info.system_time.seconds)) * 1000000000 +
          (std::uint64_t{static_cast<std::uint32_t>(info.user_time.microseconds)} + static_cast<std::uint32_t>(info.system_time.microseconds)) * 1000;
    return true;
#else
    clockid_t clock;
    struct timespec now;
    if (pthread_getcpuclockid(thread, &clock) != 0 || clock_gettime(clock, &now) != 0) return false;
    out = static_cast<std::uint64_t>(now.tv_sec) * 1000000000 + static_cast<std::uint64_t>(now.tv_nsec);
    return true;
#endif
}


} // namespace

// Services with messages to take, each at most once, so a tenant that sends much does not hold up the others.
struct ServiceQueue::Impl {
    std::mutex mutex; // may be taken with a Vm::mutex held, and never the other way round
    std::condition_variable arrived;
    std::shared_ptr<Service> first;
    Service* last = nullptr;
    bool closed = false;

    void add(const std::shared_ptr<Service>& service) noexcept {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed || service->waiting) return;
        service->waiting = true;
        (last ? last->next : first) = service;
        last = service.get();
        arrived.notify_one();
    }
    // Null once closed.
    std::shared_ptr<Service> wait() {
        std::unique_lock<std::mutex> lock(mutex);
        arrived.wait(lock, [&] { return closed || first; });
        if (closed) return nullptr;
        return pop_locked();
    }
    void close() {
        std::unique_lock<std::mutex> lock(mutex);
        closed = true;
        arrived.notify_all();
        while (first) {
            const std::shared_ptr<Service> dropped = pop_locked();
            lock.unlock(); // it can be the last to hold something
            lock.lock();
        }
    }
private:
    std::shared_ptr<Service> pop_locked() {
        std::shared_ptr<Service> service = std::move(first);
        first = std::move(service->next);
        if (!first) last = nullptr;
        service->waiting = false;
        return service;
    }
};

struct TenantVmHost::Core {
    explicit Core(HostLimits value) : limits(value) {}

    const HostLimits limits;
    CoreScheduling core_scheduling = CoreScheduling::Off; // does not change once the host is built
    std::atomic<std::size_t> most_actor_stack_bytes{SIZE_MAX}; // the same. What a tenant may ask for
    internal::PredictorFlush predictor_flush; // nor does this
    std::atomic<std::uint64_t> predictor_flushes{0};
    const std::shared_ptr<const void> root = std::make_shared<int>(0);

    // Order: Vm::mutex, then ready_mutex. registry_mutex is never held with either.
    mutable std::mutex registry_mutex;
    std::unordered_map<std::string, std::shared_ptr<Vm>> by_id;
    std::unordered_map<std::uint64_t, std::shared_ptr<Vm>> by_generation;
    std::uint64_t next_generation = 1;
    std::uint64_t admitted_heap = 0;

    std::mutex ready_mutex;
    std::condition_variable ready_cv;
    // A min-heap on CPU charged, so the next carrier goes to whichever ready VM has had the least.
    // At most one entry per VM, so it stops allocating once it has grown to the busy VM count.
    struct ReadyVm {
        std::uint64_t vtime;
        std::shared_ptr<Vm> vm;
        bool operator<(const ReadyVm& other) const { return vtime > other.vtime; }
    };
    std::vector<ReadyVm> ready_vms;
    std::uint64_t min_vtime_ns = 0; // only grows, so a VM that sat idle cannot bank credit
    std::uint32_t sleeping_carriers = 0;
    std::atomic<std::size_t> ready_hint{0}; // read without the lock, only to decide whether to keep spinning
    bool stopping = false;

    std::atomic<std::uint64_t> queued_bytes{0};
    std::atomic<std::uint64_t> actor_restarts{0};

    // A min-heap on the time, of actors waiting to run again after a restart.
    struct Backoff {
        std::uint64_t until_ns;
        std::shared_ptr<Vm> vm;
        std::uint32_t slot;
        std::uint32_t generation;
        bool operator<(const Backoff& other) const { return until_ns > other.until_ns; }
    };
    std::mutex backoff_mutex;
    std::vector<Backoff> backoff;
    mutable std::atomic<std::uint64_t> wild_accesses{0}; // counted while classifying a fault

    std::vector<std::unique_ptr<Carrier>> carriers;
    std::thread watchdog;
    std::atomic<bool> watchdog_stop{false};
    std::atomic<std::uint64_t> traps_contained{0};
    std::atomic<std::uint64_t> kills_delivered{0};

    // One table for the whole process. Compiled modules keep its address in a global, and one module
    // can serve several hosts, so a table inside a host would dangle once that host is gone. Every
    // callback finds its host from the current carrier, so the table needs no state of its own.
    static const OresVmHostApi api;

    // ------------------------------------------------------------- scheduling

    static bool has_turn_locked(const Vm& vm) {
        if (vm.rewrites) return vm.rewrites->waiting();
        return !vm.ready.empty() && (!vm.held || vm.actors[vm.ready.front()]->due != 0);
    }

    // Each ready VM holds one position however many actors it has, and positions are ordered by
    // CPU used. That is the fairness rule: a tenant with 5000 busy actors, or with turns 200
    // times longer, gets the same share of a contended carrier as one with a single quick actor.
    void schedule_locked(const std::shared_ptr<Vm>& vm) {
        if (!has_turn_locked(*vm) || vm->enqueued || vm->running >= vm->spec.limits.max_parallel_turns) return;
        const Phase phase = vm->current_phase();
        if (phase != Phase::Running && phase != Phase::Quiescing) return;
        vm->enqueued = true;
        bool wake = false;
        {
            std::lock_guard<std::mutex> lock(ready_mutex);
            std::uint64_t vtime = vm->vtime_ns.load(std::memory_order_relaxed);
            if (vtime < min_vtime_ns) {
                vtime = min_vtime_ns;
                vm->vtime_ns.store(vtime, std::memory_order_relaxed);
            }
            ready_vms.push_back(ReadyVm{vtime, vm});
            std::push_heap(ready_vms.begin(), ready_vms.end());
            ready_hint.store(ready_vms.size(), std::memory_order_relaxed);
            wake = sleeping_carriers != 0;
        }
        // A wakeup is a system call. Under load the carriers are already awake, and looking.
        if (wake) ready_cv.notify_one();
    }

    void make_ready_locked(const std::shared_ptr<Vm>& vm, std::uint32_t slot) {
        Actor& actor = *vm->actors[slot];
        if (actor.service) {
            if (!actor.mailbox.empty() && !actor.service->busy) actor.service->queue->add(actor.service);
            return;
        }
        if (actor.queued || actor.running >= actor.lanes || actor.failed.load(std::memory_order_relaxed) ||
            actor.backoff_until_ns || actor.mailbox.empty()) return;
        actor.queued = true;
        if (actor.due) vm->ready.push_front(slot);
        else vm->ready.push_back(slot);
        schedule_locked(vm);
    }

    static std::uintptr_t lowest_stack(const Carrier* c) {
        return reinterpret_cast<std::uintptr_t>(c->stack_guard_low) + kCarrierGuardBytes;
    }

    void carrier_main(Carrier* c) {
        t_carrier = c;
        // The system puts things of its own at the top of this stack, and how much differs.
        const auto room = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)) - lowest_stack(c);
        std::size_t most = most_actor_stack_bytes.load(std::memory_order_relaxed);
        const std::size_t here = room > kTurnSetupStackBytes ? room - kTurnSetupStackBytes : 0;
        while (here < most && !most_actor_stack_bytes.compare_exchange_weak(most, here, std::memory_order_relaxed)) {}
        c->alone.set_value(limits.core_scheduling == CoreSchedulingMode::Off ? CoreScheduling::Off
                                                                             : internal::schedule_this_thread_alone());
        if (predictor_flush.active()) c->stays.set_value(predictor_flush.stay(c->number));
        stack_t alt{};
        alt.ss_sp = c->signal_stack;
        alt.ss_size = kSignalStackBytes;
        // The stack from before is put back when the thread ends. What set it up, such as a sanitizer, frees the one that is
        // installed then. That would be ours, which would be freed twice, the second time as somebody else's memory.
        struct Restore {
            stack_t before{};
            ~Restore() {
                if (before.ss_flags & SS_DISABLE) before.ss_size = kSignalStackBytes; // macOS looks at it even then
                sigaltstack(&before, nullptr);
            }
        } restore;
        if (sigaltstack(&alt, &restore.before) != 0) std::abort();
        init_signal_mask(*c);
        for (;;) {
            // Work usually arrives within a few turns' time, and going to sleep costs both this
            // carrier and whoever has to wake it a system call. So look for a moment first.
            for (int spin = 0; spin < kCarrierSpins && ready_hint.load(std::memory_order_relaxed) == 0; ++spin) cpu_relax();
            std::shared_ptr<Vm> vm;
            {
                std::unique_lock<std::mutex> lock(ready_mutex);
                if (!stopping && ready_vms.empty()) {
                    ++sleeping_carriers;
                    ready_cv.wait(lock, [&] { return stopping || !ready_vms.empty(); });
                    --sleeping_carriers;
                }
                if (ready_vms.empty()) return; // stopping, nothing left
                min_vtime_ns = std::max(min_vtime_ns, ready_vms.front().vtime);
                std::pop_heap(ready_vms.begin(), ready_vms.end());
                vm = std::move(ready_vms.back().vm);
                ready_vms.pop_back();
                ready_hint.store(ready_vms.size(), std::memory_order_relaxed);
            }
            run_one_turn(c, vm);
        }
    }

    void run_one_turn(Carrier* c, const std::shared_ptr<Vm>& vm) {
        Mail mail;
        Actor* actor = nullptr;
        std::uint32_t slot = 0;
        std::uint32_t lane = 0;
        {
            std::unique_lock<std::mutex> lock(vm->mutex);
            vm->enqueued = false;
            const Phase phase = vm->current_phase();
            if ((phase != Phase::Running && phase != Phase::Quiescing) || !has_turn_locked(*vm) ||
                vm->running >= vm->spec.limits.max_parallel_turns)
                return;
            if (vm->rewrites) {
                Rewrites::One& one = vm->rewrites->all[vm->rewrites->next++];
                Actor& room = *vm->rewrites->idle.back();
                vm->rewrites->idle.pop_back();
                ++vm->running;
                schedule_locked(vm);
                lock.unlock();
                rewrite_state(c, vm, one, room);
                return;
            }
            slot = vm->ready.front();
            vm->ready.pop_front();
            actor = vm->actors[slot].get();
            actor->queued = false;
            while (actor->lanes_busy >> lane & 1) ++lane; // one is free, or it would not have been queued
            actor->lanes_busy |= std::uint64_t{1} << lane;
            ++actor->running;
            ++vm->running;
            mail = std::move(actor->mailbox.front());
            actor->mailbox.pop_front();
            if (actor->due) {
                --actor->due;
                --vm->due;
            }
            --vm->inflight;
            refund_mail_locked(*vm, mail.bytes.size());
            ++vm->turns;
            make_ready_locked(vm, slot); // a concurrent actor may take its next message now
            schedule_locked(vm); // others of this VM may run in parallel, at the back of the line
        }

        flush_predictors(c, *vm);
        TurnResult result = execute(c, vm, *actor, slot, lane, mail);
        const auto [trapped, checked, reason, fault_offset] = take_trap(c, *vm);

        Settled settled;
        bool over_budget = false;
        bool escalate = trapped && reason != FailReason::HostKill;
        {
            std::lock_guard<std::mutex> lock(vm->mutex);
            const Phase phase = vm->current_phase();
            const bool alive = phase == Phase::Running || phase == Phase::Quiescing;
            // Stopped because a turn beside it failed, not for anything it did.
            const bool collateral = reason == FailReason::HostKill && actor->failed.load(std::memory_order_relaxed);
            if (trapped && alive && (collateral || confined_to_actor(*actor, reason, checked))) {
                escalate = false;
                if (!actor->failed.load(std::memory_order_relaxed)) fail_actor_locked(vm, *actor, slot, reason);
                if (mail.listener) actor->failed_turns.push_back(std::move(mail.listener));
                else ++vm->mail_lost;
            }
            if (!trapped && result.status == Status::Ok) ++vm->good_turns;
            if (!escalate) {
                drop_held_locked(vm, c->held);
                finish_turn_locked(vm, *actor, slot, lane, over_budget, settled);
            }
        }
        if (escalate) {
            // Fails the VM first, so that nothing else can run in this actor once it is idle.
            fail(vm, reason, fault_offset);
            std::lock_guard<std::mutex> lock(vm->mutex);
            drop_held_locked(vm, c->held);
            finish_turn_locked(vm, *actor, slot, lane, over_budget, settled);
        }
        settled.report();
        // After the bookkeeping, so that a caller acting on this result sees the actor idle.
        if (mail.listener) mail.listener->done(std::move(result));
        if (over_budget) fail(vm, FailReason::CpuBudget, 0);
        maybe_retire(vm);
    }

    void flush_predictors(Carrier* c, const Vm& vm) {
        if (predictor_flush.active() && predictor_flush.before_turn(c->number, vm.generation, c->flushed_for))
            predictor_flushes.fetch_add(1, std::memory_order_relaxed);
    }

    // How the turn that this carrier just ran was ended, if it did not end by itself.
    struct Trap {
        bool trapped = false;
        bool checked = false;
        FailReason reason = FailReason::None;
        std::uint64_t fault_offset = 0;
    };
    Trap take_trap(Carrier* c, const Vm& vm) {
        Trap trap;
        if (c->trap_reason == FailReason::None) return trap;
        trap.trapped = true;
        trap.checked = c->trap_was_checked;
        trap.reason = classify(vm, c, trap.fault_offset);
        c->trap_reason = FailReason::None;
        if (trap.reason == FailReason::HostKill && c->deadline_abort_seq.load(std::memory_order_seq_cst) == c->current_seq)
            trap.reason = FailReason::TurnDeadline;
        if (trap.reason != FailReason::HostKill) traps_contained.fetch_add(1, std::memory_order_relaxed);
        return trap;
    }

    // One turn of an upgrade. The actor itself is not touched, so if this fails, nothing has happened to it.
    void rewrite_state(Carrier* c, const std::shared_ptr<Vm>& vm, Rewrites::One& one, Actor& room) {
        const OresVmGuestKind& kind = *one.way->runs;
        room.kind = &kind;
        std::uint8_t* const stored = room.instance.get() + kind.instance_bytes;
        std::memcpy(stored, one.stored.get(), kind.stored_bytes);
        const std::uint32_t yes = 1;
        std::memcpy(room.instance.get() + one.way->migrate_at, &yes, sizeof yes);
        flush_predictors(c, *vm);
        const TurnResult result = execute(c, vm, room, std::numeric_limits<std::uint32_t>::max(), 0, one.way->input);
        const Trap trap = take_trap(c, *vm);
        if (trap.trapped && trap.reason != FailReason::HostKill && !confined_to_actor(room, trap.reason, trap.checked))
            fail(vm, trap.reason, trap.fault_offset);
        const bool done = !trap.trapped && result.status == Status::Ok && result.payload.empty();
        if (done) std::memcpy(one.stored.get(), stored, kind.stored_bytes);
        std::memset(room.instance.get(), 0, std::size_t{kind.instance_bytes} + kind.stored_bytes);
        std::memset(vm->cage + room.region, 0, room.region_bytes); // this turn still counts, so the cage is there
        bool over_budget = false;
        {
            std::lock_guard<std::mutex> lock(vm->mutex);
            drop_held_locked(vm, c->held); // empty: see send_impl
            Rewrites& work = *vm->rewrites;
            if (!done && !work.stopped) {
                work.failed = &one;
                stop_rewrites_locked(*vm);
            }
            work.idle.push_back(&room); // it has the capacity
            over_budget = internal::cpu_budget_exceeded(vm->cpu_ns.load(std::memory_order_relaxed), vm->spec.limits.cpu_budget_ms);
            if (--vm->running == 0) vm->idle.notify_all();
            schedule_locked(vm);
            // From here on the upgrade can go on, and `one` and `room` with it.
        }
        if (over_budget) fail(vm, FailReason::CpuBudget, 0);
        maybe_retire(vm);
    }
    // No more of them start, and those that run end soon.
    void stop_rewrites_locked(Vm& vm) {
        vm.rewrites->stopped = true;
        // As in fail_actor_locked: a turn sees this before it begins, or is seen by the interrupt.
        for (const auto& room : vm.rewrites->rooms) room->failed.store(true, std::memory_order_seq_cst);
        interrupt_carriers(vm.generation);
    }

    // What the last turn out of a failed actor has to tell, after the lock is released.
    struct Settled {
        std::vector<std::unique_ptr<TurnListener>> turns;
        std::list<Mail> abandoned;
        TurnResult result;
        void report() {
            for (auto& turn : turns) turn->done(result);
            for (auto& mail : abandoned)
                if (mail.listener) mail.listener->done(result);
        }
    };

    // Closes the actor to new turns and stops the ones in it. Resetting its memory waits for them.
    void fail_actor_locked(const std::shared_ptr<Vm>& vm, Actor& actor, std::uint32_t slot, FailReason reason) {
        actor.failure = reason;
        actor.ending = !restart_allowed_locked(vm, actor, slot);
        actor.failed.store(true, std::memory_order_seq_cst);
        if (actor.queued) {
            vm->ready.erase(std::find(vm->ready.begin(), vm->ready.end(), slot));
            actor.queued = false;
        }
        // Under the lock, so none of these can already be a turn of the restarted actor.
        if (actor.running > 1) interrupt_carriers(vm->generation, (std::uint64_t{actor.generation} << 32) | slot);
    }

    void settle_failure_locked(Vm& vm, Actor& actor, std::uint32_t slot, bool alive, Settled& out) {
        out.turns = std::move(actor.failed_turns);
        actor.failed_turns.clear();
        out.result.failure = actor.failure;
        if (!alive) { // the VM ended first, and the actor with it
            out.result.status = Status::TenantFailed;
            out.result.failure = FailReason::None;
        } else if (actor.ending) {
            out.result.status = Status::ActorTerminated;
            terminate_actor_locked(vm, actor, slot, out.abandoned);
        } else {
            out.result.status = Status::ActorRestarted;
            reset_actor_locked(vm, actor);
            ++vm.actor_restarts;
            actor_restarts.fetch_add(1, std::memory_order_relaxed);
            actor.failed.store(false, std::memory_order_seq_cst);
        }
    }

    void finish_turn_locked(const std::shared_ptr<Vm>& vm, Actor& actor, std::uint32_t slot, std::uint32_t lane,
                            bool& over_budget, Settled& settled) {
        actor.lanes_busy &= ~(std::uint64_t{1} << lane);
        --actor.running;
        if (--vm->running == 0 && vm->held) vm->idle.notify_all();
        const std::uint64_t budget = vm->spec.limits.cpu_budget_ms;
        over_budget = internal::cpu_budget_exceeded(vm->cpu_ns.load(std::memory_order_relaxed), budget);
        const Phase phase = vm->current_phase();
        const bool alive = phase == Phase::Running || phase == Phase::Quiescing;
        const bool idle = actor.running == 0;
        if (idle && actor.failed.load(std::memory_order_relaxed)) settle_failure_locked(*vm, actor, slot, alive, settled);
        if (alive) {
            if (actor.live && !release_if_done_locked(*vm, actor, slot)) make_ready_locked(vm, slot);
            schedule_locked(vm);
        }
    }

    // Only where the fault itself shows that memory outside this actor is untouched. A bounds-checked
    // guest stopping itself did so before the access. Running out of stack or CPU touches nothing.
    // A memory fault in such a guest should be impossible, so it says the checks failed, and is not
    // something to carry on from in this VM.
    static bool confined_to_actor(const Actor& actor, FailReason reason, bool checked) {
        if (!(actor.kind->flags & ORES_VM_KIND_RESTARTABLE)) return false;
        return (reason == FailReason::Trap && checked) || reason == FailReason::StackOverflow ||
               reason == FailReason::TurnDeadline;
    }

    // Counts this failure against the window. If it still fits, holds the actor back for a while, so
    // that a crash loop costs little until the budget ends it.
    bool restart_allowed_locked(const std::shared_ptr<Vm>& vm, Actor& actor, std::uint32_t slot) {
        const VmLimits& limits = vm->spec.limits;
        const std::uint64_t now = now_ns();
        const std::uint64_t window_ns = std::uint64_t{limits.restart_window_ms} * 1000000;
        while (!actor.recent_failures_ns.empty() && now - actor.recent_failures_ns.front() >= window_ns)
            actor.recent_failures_ns.pop_front();
        actor.recent_failures_ns.push_back(now);
        const std::size_t failures = actor.recent_failures_ns.size();
        if (failures > limits.restart_budget) return false;
        if (limits.restart_backoff_ms) {
            actor.backoff_until_ns = restart_backoff_deadline_ns(now, limits.restart_backoff_ms, failures);
            std::lock_guard<std::mutex> lock(backoff_mutex);
            backoff.push_back(Backoff{actor.backoff_until_ns, vm, slot, actor.generation});
            std::push_heap(backoff.begin(), backoff.end());
        }
        return true;
    }

    // The watchdog's job, since nothing else runs while every actor of a VM may be waiting.
    void release_backoffs(std::uint64_t now) {
        std::vector<Backoff> due;
        {
            std::lock_guard<std::mutex> lock(backoff_mutex);
            while (!backoff.empty() && backoff.front().until_ns <= now) {
                std::pop_heap(backoff.begin(), backoff.end());
                due.push_back(std::move(backoff.back()));
                backoff.pop_back();
            }
        }
        for (const Backoff& entry : due) {
            std::lock_guard<std::mutex> lock(entry.vm->mutex);
            Actor& actor = *entry.vm->actors[entry.slot];
            if (!actor.live || actor.generation != entry.generation || actor.backoff_until_ns != entry.until_ns) continue;
            actor.backoff_until_ns = 0;
            const Phase phase = entry.vm->current_phase();
            if (phase == Phase::Running || phase == Phase::Quiescing) make_ready_locked(entry.vm, entry.slot);
        }
    }

    // Its queued mail has nowhere to go, so it is reported rather than dropped. The caller of each
    // queued call hears, and the VM counts the rest, so that this cannot look like a clean finish.
    void terminate_actor_locked(Vm& vm, Actor& actor, std::uint32_t slot, std::list<Mail>& abandoned) {
        for (auto& mail : actor.mailbox) {
            refund_mail_locked(vm, mail.bytes.size());
            --vm.inflight;
            ++vm.mail_abandoned;
        }
        abandoned = std::move(actor.mailbox);
        actor.mailbox.clear();
        vm.due -= actor.due;
        actor.due = 0;
        ++vm.actors_terminated;
        actor.terminated_generation = actor.generation;
        release_actor_locked(vm, actor, slot);
    }

    bool was_terminated_locked(Vm& vm, std::uint64_t ref) const {
        const auto slot = static_cast<std::uint32_t>(ref);
        if (slot >= vm.actors.size()) return false;
        const auto generation = static_cast<std::uint32_t>((ref & ~(std::uint64_t{1} << 63)) >> 32);
        return vm.actors[slot]->terminated_generation == generation;
    }

    // An I/O service is owned by a single actor incarnation. Revocation
    // MUST precede restart, memory scrub, and slot reuse. It is a lock-free
    // trusted host callback; an impossible failure is host-integrity fatal.
    static void revoke_actor_fs_locked(Actor& actor) noexcept {
        const HostFsLifecycleBinding bound = actor.fs_lifecycle;
        if (!bound.revoke) return;
        const HostFsActorIdentity identity = actor.fs_bound_owner;
        actor.fs_lifecycle = {};
        actor.fs_bound_owner = {};
        if (!bound.revoke(bound.trusted_service, identity)) std::abort();
    }

    // As it was when spawned, except for what the guest committed to its stored state, and its mail.
    void reset_actor_locked(Vm& vm, Actor& actor) {
        revoke_actor_fs_locked(actor);
        // Restart preserves actor_ref: deny old tickets on the new incarnation.
        actor.fs_incarnation = internal::next_fs_incarnation(actor.fs_incarnation);
        set_waits_locked(vm, actor, 0); // the guest forgets what waited when it starts again
        clear_memory(vm, actor);
    }
    static void clear_memory(Vm& vm, Actor& actor) {
        std::memset(vm.cage + actor.region, 0, actor.region_bytes);
        if (actor.kind->instance_bytes) std::memset(actor.instance.get(), 0, actor.kind->instance_bytes);
        if (actor.heap_allocator) actor.heap_allocator->reset();
        actor.stale = false;
    }
    // The first thing that happens to an actor's memory after a switch.
    static void take_over(Vm& vm, Actor& actor) {
        clear_memory(vm, actor);
        const std::uint32_t one = 1;
        std::memcpy(actor.instance.get() + vm.spec.contract->kinds[actor.kind_index].taken_over_at, &one, sizeof one);
    }

    FailReason classify(const Vm& vm, Carrier* c, std::uint64_t& fault_offset) const {
        if (c->trap_reason != FailReason::WildAccess) return c->trap_reason;
        const auto address = c->fault_address;
        const auto cage = reinterpret_cast<std::uintptr_t>(vm.cage);
        if (address >= cage && address - cage < kCageBytes) {
            fault_offset = address - cage;
            return FailReason::MemoryFault;
        }
        const auto guard = reinterpret_cast<std::uintptr_t>(c->stack_guard_low);
        if (address >= guard && address - guard < kCarrierGuardBytes) return FailReason::StackOverflow;
        wild_accesses.fetch_add(1, std::memory_order_relaxed);
        if (limits.abort_on_wild_access) std::abort();
        return FailReason::WildAccess;
    }

    struct GuestCall {
        Carrier* c;
        const OresVmGuestKind* kind;
        const OresVmHostApi* api;
        void* instance;
        std::uint8_t* cage;
        std::uint64_t self;
        std::uint32_t state, input, input_length, output, capacity;
        std::uintptr_t start; // of its stack, or 0 to go on where the host is
        std::int64_t value;
    };
    static void call_guest(void* raw) {
        auto* g = static_cast<GuestCall*>(raw);
#if defined(ORES_VM_TSAN_INTERRUPTS)
        g->value = run_guest_code(g->c, g->kind, g->api, g->instance, g->cage, g->self, g->state, g->input, g->input_length, g->output, g->capacity);
#else
        g->value = g->kind->turn(g->api, g->instance, g->cage, g->self, g->state, g->input, g->input_length, g->output, g->capacity);
#endif
    }

    // Trivially destructible locals only: a recovery longjmps over this frame's callee.
    static bool enter_guest(Carrier* c, const OresVmGuestKind* kind, const OresVmHostApi* api, void* instance,
                            std::uint8_t* cage, std::uint64_t self, std::uint32_t state, std::uint32_t input,
                            std::uint32_t input_length, std::uint32_t output, std::uint32_t capacity,
                            std::uint32_t stack_bytes, std::int64_t* out) {
        // The guard stays where it is, and the turn starts this far above it. So the depth is the same on every carrier, and
        // there is nothing to change between two tenants, and nothing that could fail.
        GuestCall guest{c, kind, api, instance, cage, self, state, input, input_length, output, capacity,
                        stack_bytes ? lowest_stack(c) + (stack_bytes & ~std::uint32_t{15}) : 0, 0};
        if (guest.start >= reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0)) - 4096) std::abort(); // open() prevents it
        if (ORES_VM_SETJMP(c->resume) != 0) {
            c->in_guest = 0;
#if defined(ORES_VM_TSAN_INTERRUPTS)
            c->in_guest_code = 0;
#endif
            restore_signal_mask(*c);
            return false;
        }
        c->in_guest = 1;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        // An interrupt that landed before in_guest was set must not be lost.
        if (c->abort_seq.load(std::memory_order_acquire) == c->turn_seq.load(std::memory_order_acquire)) {
            c->in_guest = 0;
            c->trap_reason = FailReason::HostKill;
            return false;
        }
        if (guest.start) atto_vm_call_lower(&call_guest, &guest, reinterpret_cast<void*>(guest.start));
        else call_guest(&guest);
        c->in_guest = 0;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        *out = guest.value;
        return true;
    }

    static std::uint32_t lane_bytes(const OresVmGuestKind& kind, std::uint32_t lanes) {
        return lanes == 1 ? kind.scratch_bytes : static_cast<std::uint32_t>(align_up(kind.scratch_bytes, kAlignment));
    }
    static std::uint64_t scratch_offset(const Actor& actor, std::uint32_t lane) {
        return std::uint64_t{actor.region} + actor.kind->state_bytes + actor.kind->heap_bytes +
               std::uint64_t{lane} * lane_bytes(*actor.kind, actor.lanes);
    }

    TurnResult execute(Carrier* c, const std::shared_ptr<Vm>& shared, Actor& actor, std::uint32_t slot,
                       std::uint32_t lane, const Mail& mail) {
        Vm& vm = *shared;
        TurnResult result;
        if (actor.stale) take_over(vm, actor); // never set for a concurrent actor, so nobody else is in it
        const OresVmGuestKind* kind = actor.kind;
        const auto scratch = static_cast<std::uint32_t>(scratch_offset(actor, lane));
        const auto input_length = static_cast<std::uint32_t>(mail.bytes.size());
        const auto output = static_cast<std::uint32_t>(align_up(scratch + std::uint64_t{input_length}, kAlignment));
        const std::uint32_t scratch_end = scratch + kind->scratch_bytes;
        // Alignment can carry the output past the end of a small scratch area. The host reads the
        // reply from here afterward, so capacity must never reach beyond this actor's region.
        const std::uint32_t capacity = output < scratch_end ? std::min(scratch_end - output, vm.spec.limits.max_reply_bytes) : 0;
        if (input_length) std::memcpy(vm.cage + scratch, mail.bytes.data(), input_length);
        const std::uint64_t self = (std::uint64_t{actor.generation} << 32) | slot;

        c->vm = &shared;
        c->actor = &actor;
        c->actor_slot = slot;
        c->lane = lane;
        c->trap_reason = FailReason::None;
        c->trap_was_checked = false;
        const std::uint64_t started = now_ns();
        c->started_ns.store(started, std::memory_order_relaxed);
        c->deadline_ms.store(vm.spec.limits.turn_deadline_ms, std::memory_order_relaxed);
        c->restartable_turn.store((kind->flags & ORES_VM_KIND_RESTARTABLE) != 0, std::memory_order_relaxed);
        c->vm_generation.store(vm.generation, std::memory_order_seq_cst);
        c->actor_ref.store(self, std::memory_order_seq_cst);
        c->current_seq = c->turn_seq.fetch_add(1, std::memory_order_seq_cst) + 1; // now odd
        c->fs_turn = internal::FsTurnAuth{vm.generation, self, actor.fs_incarnation,
                                            c->current_seq, actor.region, actor.region_bytes,
                                            scratch, kind->scratch_bytes};
        std::int64_t value = 0;
        bool completed = false;
        // Pairs with fail(): it publishes the phase and then scans carriers, this announces
        // the turn and then reads the phase, so at least one of the two sees the other. The same
        // holds for fail_actor_locked() and the actor's failed flag.
        if ((vm.current_phase() == Phase::Running || vm.current_phase() == Phase::Quiescing) &&
            !actor.failed.load(std::memory_order_seq_cst)) {
            completed = enter_guest(c, kind, &api, actor.instance.get(), vm.cage, self, actor.region, scratch,
                                    input_length, output, capacity, vm.spec.limits.actor_stack_bytes, &value);
        } else {
            c->trap_reason = FailReason::HostKill;
        }
        c->turn_seq.fetch_add(1, std::memory_order_seq_cst); // even again
        c->fs_turn = {}; // cannot carry authority to a later tenant or turn
        c->actor_slot = 0;
        c->lane = 0;
        const std::uint64_t spent = now_ns() - started;
        internal::charge_cpu(vm.cpu_ns, spent);
        vm.vtime_ns.fetch_add(spent, std::memory_order_relaxed);
        c->vm = nullptr;
        c->actor = nullptr;

        if (!completed) {
            result.status = Status::TenantFailed;
            return result;
        }
        if (value < 0) {
            result.status = Status::GuestError;
            result.guest_code = value;
            return result;
        }
        if (!ORES_VM_HOST_CHECK(static_cast<std::uint64_t>(value) <= capacity)) {
            result.status = Status::ReplyTooLarge;
            return result;
        }
        result.status = Status::Ok;
        // memcpy loads the end of its source early, so a wild length reaches past the cage and its guard.
        const std::uint64_t length = internal::clamp_index(static_cast<std::uint64_t>(value), std::uint64_t{capacity} + 1);
        result.payload.assign(vm.cage + output, vm.cage + output + length);
        return result;
    }

    // ------------------------------------------------------------- mail quota

    // Mail is host memory that tenants choose the size of, so it is charged twice: to the VM, so
    // no tenant can hold more than its share, and to the host, so all of them together cannot
    // run the process out of memory. That would end every tenant, not just the greedy one.
    bool charge_mail_locked(Vm& vm, std::size_t bytes) { return charge_locked(vm, bytes + kMailOverheadBytes); }
    bool charge_locked(Vm& vm, std::uint64_t cost) {
        if (cost > vm.spec.limits.max_queued_bytes - std::min(vm.spec.limits.max_queued_bytes, vm.queued_bytes)) return false;
        std::uint64_t total = queued_bytes.load(std::memory_order_relaxed);
        do {
            if (cost > limits.max_queued_bytes - std::min(limits.max_queued_bytes, total)) return false;
        } while (!queued_bytes.compare_exchange_weak(total, total + cost, std::memory_order_relaxed));
        vm.queued_bytes += cost;
        return true;
    }
    void refund_mail_locked(Vm& vm, std::size_t bytes) { refund_locked(vm, bytes + kMailOverheadBytes); }
    void refund_locked(Vm& vm, std::uint64_t cost) {
        vm.queued_bytes -= cost;
        queued_bytes.fetch_sub(cost, std::memory_order_relaxed);
    }

    // ----------------------------------------------------------- guest memory

    bool ensure_committed_locked(Vm& vm, std::uint64_t end) {
        if (end <= vm.committed) return true;
        if (end > vm.spec.limits.heap_bytes + page_size()) return false;
        const std::uint64_t target = std::min(align_up(std::max(end, vm.committed + kCommitStepBytes), page_size()),
                                              align_up(vm.spec.limits.heap_bytes + page_size(), page_size()));
        if (mprotect(vm.cage + vm.committed, target - vm.committed, PROT_READ | PROT_WRITE) != 0) return false;
        vm.committed = target;
        return true;
    }

    static std::uint64_t page_size() {
        static const std::uint64_t size = static_cast<std::uint64_t>(sysconf(_SC_PAGESIZE));
        return size;
    }

    // Offset 0 stays unmapped, so a null offset faults like a null pointer.
    bool allocate_region_locked(Vm& vm, std::uint32_t bytes, std::uint32_t& out) {
        auto reuse = vm.free_regions.find(bytes);
        if (reuse != vm.free_regions.end() && !reuse->second.empty()) {
            out = reuse->second.back();
            reuse->second.pop_back();
            vm.used += bytes;
            return true;
        }
        const std::uint64_t start = vm.bump;
        const std::uint64_t end = start + bytes;
        if (end - page_size() > vm.spec.limits.heap_bytes || !ensure_committed_locked(vm, end)) return false;
        vm.bump = end;
        vm.used += bytes;
        out = static_cast<std::uint32_t>(start);
        return true;
    }

    std::uint32_t lanes_of(const Vm& vm, const OresVmGuestKind& kind) const {
        return kind.flags & ORES_VM_KIND_CONCURRENT
            ? std::min({vm.spec.limits.max_parallel_turns, limits.carriers, kMaxLanes}) : 1;
    }
    static std::uint64_t region_bytes_of(const OresVmGuestKind& kind, std::uint32_t lanes) {
        return align_up(std::uint64_t{kind.state_bytes} + kind.heap_bytes + std::uint64_t{lanes} * lane_bytes(kind, lanes), kAlignment);
    }

    Status spawn_locked(const std::shared_ptr<Vm>& vm, std::uint32_t kind_index, std::uint64_t& out_ref,
                        const std::shared_ptr<Service>& service = nullptr) {
        Vm& v = *vm;
        if (!ORES_VM_HOST_CHECK(kind_index < v.spec.module->kind_count)) return Status::BadKind;
        const OresVmGuestKind* kind = &v.spec.module->kinds[internal::clamp_index(kind_index, v.spec.module->kind_count)];
        if (service) {
            service->kind.scratch_bytes = kind->scratch_bytes;
            kind = &service->kind;
        }
        if (v.live_actors >= v.spec.limits.max_actors) return Status::ActorQuota;
        const std::uint32_t lanes = lanes_of(v, *kind);
        const std::uint64_t wanted = service ? 0 : region_bytes_of(*kind, lanes);
        if (wanted > kMaxActorBytes) return Status::HeapBudget;
        const auto bytes = static_cast<std::uint32_t>(wanted);
        if (std::uint64_t{kind->instance_bytes} + kind->stored_bytes > v.spec.limits.heap_bytes - std::min(v.spec.limits.heap_bytes, v.instance_bytes))
            return Status::HeapBudget;
        std::unique_ptr<std::uint8_t[]> instance;
        const std::uint64_t instance_total = std::uint64_t{kind->instance_bytes} + kind->stored_bytes;
        if (instance_total) instance.reset(new std::uint8_t[instance_total]());
        // Allocate trusted sidecars BEFORE region admission: no host allocation
        // occurs when this actor calls alloc/free or after a guest restart.
        std::unique_ptr<ActorSlabHeap32> heap_allocator;
        if (kind->heap_bytes != 0)
            heap_allocator = std::make_unique<ActorSlabHeap32>(kind->heap_bytes);
        std::uint32_t region = 0;
        if (!allocate_region_locked(v, bytes, region)) return Status::HeapBudget;
        std::uint32_t slot;
        if (!v.free_slots.empty()) {
            slot = v.free_slots.back();
            v.free_slots.pop_back();
        } else {
            slot = static_cast<std::uint32_t>(v.actors.size());
            v.actors.push_back(std::make_unique<Actor>());
        }
        Actor& actor = *v.actors[slot];
        actor.kind = kind;
        actor.kind_index = kind_index;
        actor.waits_at = vm->has_contract && !service ? vm->spec.contract->kinds[kind_index].waits_at : 0;
        actor.left_behind = false;
        actor.stale = false;
        actor.fs_lifecycle = {};
        actor.fs_bound_owner = {};
        actor.fs_incarnation = 1; // a reused slot has a new actor ref generation
        actor.region = region;
        actor.region_bytes = bytes;
        if (heap_allocator) heap_allocator->bind(v.cage, static_cast<std::uint32_t>(
            std::uint64_t{region} + kind->state_bytes));
        actor.heap_allocator = std::move(heap_allocator);
        actor.instance = std::move(instance);
        v.instance_bytes += std::uint64_t{kind->instance_bytes} + kind->stored_bytes;
        actor.recent_failures_ns.clear();
        actor.backoff_until_ns = 0;
        actor.lanes = lanes;
        actor.lanes_busy = 0;
        actor.failed.store(false, std::memory_order_relaxed);
        actor.ending = false;
        actor.service = service;
        actor.live = true;
        actor.stopping = false;
        ++v.live_actors;
        out_ref = (std::uint64_t{actor.generation} << 32) | slot;
        if (service) service->ref = out_ref;
        return Status::Ok;
    }

    // Scrubs before reuse, so a later actor can never read what this one left behind.
    void release_actor_locked(Vm& vm, Actor& actor, std::uint32_t slot) {
        revoke_actor_fs_locked(actor);
        std::memset(vm.cage + actor.region, 0, actor.region_bytes);
        vm.free_regions[actor.region_bytes].push_back(actor.region);
        vm.used -= actor.region_bytes;
        vm.instance_bytes -= std::uint64_t{actor.kind->instance_bytes} + actor.kind->stored_bytes;
        actor.instance.reset();
        actor.heap_allocator.reset();
        actor.kind = nullptr; // a service's is about to go
        actor.service.reset();
        set_waits_locked(vm, actor, 0);
        actor.live = false;
        actor.stopping = false;
        actor.reserved = 0; // the turns that hold messages for it will find it gone
        actor.fs_incarnation = internal::next_fs_incarnation(actor.fs_incarnation);
        ++actor.generation;
        // Past the last generation a ref could be reused, so this slot is simply retired.
        if (actor.generation < kMaxGeneration) vm.free_slots.push_back(slot);
        --vm.live_actors;
    }

    // A stopped actor first answers what it accepted, including messages that a turn still holds, and finishes what waits.
    bool release_if_done_locked(Vm& vm, Actor& actor, std::uint32_t slot) {
        if (!actor.stopping || actor.running || !actor.mailbox.empty() || actor.reserved || actor.waits) return false;
        release_actor_locked(vm, actor, slot);
        return true;
    }

    void stop_locked(Vm& vm, Actor& actor, std::uint32_t slot) {
        actor.stopping = true;
        revoke_actor_fs_locked(actor);
        release_if_done_locked(vm, actor, slot);
    }

    // ---------------------------------------------------------------- upgrade

    static constexpr std::uint32_t kMaxStartBytes = 4096;
    static const std::uint8_t* message_at(const AttoVmGuestContract& contract, std::uint32_t kind, std::uint32_t index) {
        return contract.kinds[kind].messages + std::size_t{index} * (contract.start_bytes + ATTO_VM_MESSAGE_DIGEST_BYTES);
    }
    // The digest of the message that these bytes start like, or null. Nothing else in them is looked at.
    static const std::uint8_t* find_message(const AttoVmGuestContract& contract, std::uint32_t kind, const std::uint8_t* bytes) {
        std::uint32_t low = 0, high = contract.kinds[kind].message_count;
        while (low < high) {
            const std::uint32_t middle = low + (high - low) / 2;
            const std::uint8_t* const entry = message_at(contract, kind, middle);
            const int order = std::memcmp(entry, bytes, contract.start_bytes);
            if (order == 0) return entry + contract.start_bytes;
            if (order < 0) low = middle + 1;
            else high = middle;
        }
        return nullptr;
    }
    static bool same_message(const std::uint8_t* one, const std::uint8_t* other) {
        return one && other && std::memcmp(one, other, ATTO_VM_MESSAGE_DIGEST_BYTES) == 0;
    }
    static bool same_messages(const AttoVmGuestContract& had, const AttoVmGuestContract& has, std::uint32_t kind) {
        const std::size_t count = had.kinds[kind].message_count;
        return has.start_bytes == had.start_bytes && has.kinds[kind].message_count == count &&
               (!count || std::memcmp(had.kinds[kind].messages, has.kinds[kind].messages,
                                      count * (had.start_bytes + ATTO_VM_MESSAGE_DIGEST_BYTES)) == 0);
    }
    static bool same_messages(const AttoVmGuestContract& had, const AttoVmGuestContract& has) {
        for (std::uint32_t kind = 0; kind < had.kind_count && kind < has.kind_count; ++kind)
            if (!same_messages(had, has, kind)) return false;
        return true;
    }

    // Whether a message can be sent to this actor now. InterfaceChanged: the code that will run does not take it.
    // MailboxFull: the code that will run takes it, and the code that runs now does not, so it can be sent after the upgrade.
    // An answer that a receive waits for goes to the code that asked, so what the next version takes does not matter.
    static Status takes_locked(const Vm& vm, const Actor& actor, const std::uint8_t* bytes, std::size_t count, bool waited_for = false) {
        const AttoVmGuestContract* const next = waited_for ? nullptr : vm.next;
        if (!next && !vm.checks_mail) return Status::Ok;
        const std::uint32_t kind = actor.kind_index;
        const AttoVmGuestContract& now = *vm.spec.contract;
        if (count < now.start_bytes) return Status::Ok; // no message, and the guest says so
        if (!next) return find_message(now, kind, bytes) ? Status::Ok : Status::InterfaceChanged;
        if (kind >= next->kind_count) return Status::Ok; // the upgrade will be refused because of this actor
        const std::uint8_t* const then = find_message(*next, kind, bytes);
        if (!then) return Status::InterfaceChanged;
        return same_message(find_message(now, kind, bytes), then) ? Status::Ok : Status::MailboxFull;
    }

    // Whether an upgrade gives this actor the new code.
    static bool switches(const Vm& vm, const Actor& actor) {
        return !actor.service && !actor.left_behind && keeps_state(vm.spec.contract->kinds[actor.kind_index]);
    }
    static void set_waits_locked(Vm& vm, Actor& actor, std::uint32_t waits) {
        if (vm.finishes_old && switches(vm, actor)) {
            vm.waiting -= actor.waits != 0;
            vm.waiting += waits != 0;
        }
        actor.waits = waits;
    }

    // No turn of this VM runs. From here to end_old_work_locked, its actors handle what the next version cannot read, and what
    // came before that. An actor with receives that wait also handles the answers to them, before any other mail, so that none
    // of its receives starts on the old code only because others have not ended.
    void begin_old_work_locked(const std::shared_ptr<Vm>& vm, const AttoVmGuestContract& next) {
        const AttoVmGuestContract& now = *vm->spec.contract;
        vm->finishes_old = true;
        if (!same_messages(now, next)) vm->next = &next;
        for (const auto& actor : vm->actors) {
            if (!actor->live || actor->service || actor->left_behind) continue;
            if (vm->next && !same_messages(now, next, actor->kind_index)) {
                std::size_t place = 0;
                for (const Mail& mail : actor->mailbox) {
                    ++place;
                    if (mail.bytes.size() < now.start_bytes) continue;
                    const std::uint8_t* const had = find_message(now, actor->kind_index, mail.bytes.data());
                    if (had && !same_message(had, find_message(next, actor->kind_index, mail.bytes.data()))) actor->due = place;
                }
            }
            if (actor->waits && switches(*vm, *actor)) {
                ++vm->waiting;
                auto place = std::next(actor->mailbox.begin(), static_cast<std::ptrdiff_t>(actor->due));
                for (auto mail = place; mail != actor->mailbox.end();) {
                    const auto here = mail++;
                    if (!here->answer) continue;
                    if (here == place) ++place;
                    else actor->mailbox.splice(place, actor->mailbox, here);
                    ++actor->due;
                }
            }
            vm->due += actor->due;
        }
        if (!vm->due) return;
        std::stable_partition(vm->ready.begin(), vm->ready.end(), [&](std::uint32_t slot) { return vm->actors[slot]->due != 0; });
        schedule_locked(vm);
    }
    static void end_old_work_locked(Vm& vm) {
        vm.next = nullptr;
        vm.finishes_old = false;
        vm.waiting = 0;
        if (!vm.due) return;
        for (const auto& actor : vm.actors) actor->due = 0;
        vm.due = 0;
    }
    // Puts an answer into its actor's mailbox. It was counted with the request.
    void deliver_answer_locked(const std::shared_ptr<Vm>& vm, Actor& actor, std::uint32_t slot, std::list<Mail>& mail) {
        mail.front().answer = true;
        if (!vm->finishes_old || !actor.waits || !switches(*vm, actor)) {
            actor.mailbox.splice(actor.mailbox.end(), mail);
        } else {
            actor.mailbox.splice(std::next(actor.mailbox.begin(), static_cast<std::ptrdiff_t>(actor.due)), mail);
            ++actor.due;
            ++vm->due;
            if (actor.queued) { // behind others, which do not run now
                const auto place = std::find(vm->ready.begin(), vm->ready.end(), slot);
                std::rotate(vm->ready.begin(), place, std::next(place));
                schedule_locked(vm);
            }
        }
        make_ready_locked(vm, slot);
    }

    static bool keeps_state(const AttoVmKindContract& contract) {
        return std::any_of(std::begin(contract.state_digest), std::end(contract.state_digest), [](std::uint8_t byte) { return byte != 0; });
    }
    static bool valid_contract(const AttoVmGuestContract* contract, const OresVmGuestModule& module) {
        if (!contract || contract->version != ATTO_VM_CONTRACT_VERSION || contract->kind_count != module.kind_count || !contract->kinds ||
            !contract->start_bytes || contract->start_bytes > kMaxStartBytes)
            return false;
        for (std::uint32_t i = 0; i < module.kind_count; ++i) {
            const std::uint32_t at = contract->kinds[i].taken_over_at, size = module.kinds[i].instance_bytes;
            if (keeps_state(contract->kinds[i]) &&
                (!module.kinds[i].stored_bytes || at % sizeof at || size < sizeof at || at > size - sizeof at)) return false;
            const std::uint32_t migrate_at = contract->kinds[i].migrate_at;
            if (migrate_at && (!keeps_state(contract->kinds[i]) || migrate_at % sizeof at || size < sizeof at || migrate_at > size - sizeof at ||
                (contract->kinds[i].field_count && !contract->kinds[i].fields) || (contract->kinds[i].block_count && !contract->kinds[i].blocks)))
                return false;
            const std::uint32_t waits = contract->kinds[i].waits_at, stored = module.kinds[i].stored_bytes;
            if (waits && (!(module.kinds[i].flags & ORES_VM_KIND_COMMITS) || waits % sizeof(std::uint16_t) ||
                stored < 2 * sizeof(std::uint16_t) || waits > stored - 2 * sizeof(std::uint16_t))) return false;
            const std::uint32_t count = contract->kinds[i].message_count;
            if (count && !contract->kinds[i].messages) return false;
            for (std::uint32_t m = 1; m < count; ++m) // find_message relies on it
                if (std::memcmp(message_at(*contract, i, m - 1), message_at(*contract, i, m), contract->start_bytes) >= 0) return false;
        }
        return true;
    }

    // What one actor gets with its new code. All of it is there before anything changes.
    struct Move {
        std::uint32_t slot = 0;
        std::uint32_t lanes = 1;
        std::uint32_t region = 0;
        std::uint32_t region_bytes = 0;
        bool new_region = false;
        std::unique_ptr<std::uint8_t[]> instance; // null: the old one has the right size
        std::unique_ptr<ActorSlabHeap32> heap_allocator;
    };
    // Room in the list, so that giving a region back cannot fail.
    static void reserve_free_region(Vm& vm, std::uint32_t bytes) {
        auto& regions = vm.free_regions[bytes];
        if (regions.size() + vm.actors.size() > regions.capacity()) regions.reserve(regions.size() + 2 * vm.actors.size());
    }

    // The kind numbers are in the actors' references and in the host's services. The last kinds may be gone: see needs_gone_kind.
    // A kind with state can take other messages than before: begin_old_work_locked.
    static bool same_interface(const AttoVmGuestContract& had, const OresVmGuestModule& old, const AttoVmGuestContract& has,
                               const OresVmGuestModule& next, std::uint32_t& kind) {
        kind = 0;
        if (has.start_bytes != had.start_bytes) return false; // a message is checked for its length once, and looked up in both
        for (kind = 0; kind < had.kind_count && kind < has.kind_count; ++kind)
            if (std::memcmp(had.kinds[kind].interface_digest, has.kinds[kind].interface_digest, sizeof has.kinds[kind].interface_digest) != 0 ||
                next.kinds[kind].scratch_bytes < old.kinds[kind].scratch_bytes || // mail that is waiting fits into the old size
                // An actor that stays on its code has to understand the others for as long as it lives.
                (!(keeps_state(had.kinds[kind]) && keeps_state(has.kinds[kind])) && !same_messages(had, has, kind)))
                return false;
        return true;
    }
    // Whether the actor is of a kind that is gone, or stays on code that can start one.
    static bool needs_gone_kind(const Vm& vm, const Actor& actor, std::uint32_t kind_count) {
        if (actor.kind_index >= kind_count) return true;
        if (actor.service) return false;
        if (actor.left_behind) return actor.left_kinds > kind_count;
        return !keeps_state(vm.spec.contract->kinds[actor.kind_index]) && vm.spec.module->kind_count > kind_count;
    }
    // Fields by their digest.
    struct Known {
        std::uint32_t cells = 0;
        std::uint64_t first = 0; // number of its first cell
    };
    static std::map<std::string_view, Known> by_name(const AttoVmField* fields, std::uint32_t count) {
        std::map<std::string_view, Known> known;
        std::uint64_t cells = 0;
        for (std::uint32_t i = 0; i < count; ++i) {
            known.emplace(name_of(fields[i]), Known{fields[i].cells, cells});
            cells += fields[i].cells;
        }
        return known;
    }
    static bool has(const std::map<std::string_view, Known>& known, const AttoVmField& field) {
        const auto at = known.find(name_of(field));
        return at != known.end() && at->second.cells == field.cells;
    }
    static std::string_view name_of(const AttoVmField& field) {
        return {reinterpret_cast<const char*>(field.digest), sizeof field.digest};
    }
    // The input of a rewriting turn: where the code that runs has each cell of `stored`. False if it does not have one.
    static bool describe_cells(const AttoVmKindContract& stored, const AttoVmField* known, std::uint32_t count, std::vector<std::uint8_t>& input) {
        const auto list = by_name(known, count);
        for (std::uint32_t i = 0; i < stored.field_count; ++i) {
            const AttoVmField& field = stored.fields[i];
            if (!has(list, field)) return false;
            const std::uint64_t first = list.find(name_of(field))->second.first;
            if (first + field.cells > 1u << 16) return false; // a number has two bytes
            for (std::uint32_t cell = 0; cell < field.cells; ++cell) {
                const std::uint64_t number = first + cell;
                input.insert(input.end(), {static_cast<std::uint8_t>(field.forms[cell]), static_cast<std::uint8_t>(number & 255),
                                           static_cast<std::uint8_t>(number >> 8)});
            }
        }
        return true;
    }
    // In order: a block of the next version that reads the old fields, one of the old version that writes the next one's, and
    // if there is none, the fields themselves, when none gets lost and the new ones have literals.
    static Way find_way(const AttoVmGuestContract& had, const OresVmGuestModule& old, const AttoVmGuestContract& has,
                        const OresVmGuestModule& next, std::uint32_t kind) {
        Way way;
        const AttoVmKindContract &from = had.kinds[kind], &to = has.kinds[kind];
        if (next.kinds[kind].stored_bytes != old.kinds[kind].stored_bytes) return way; // the adapters would not find the slots
        if (std::memcmp(from.state_digest, to.state_digest, sizeof to.state_digest) == 0) {
            way.is = Way::Is::SameState;
            return way;
        }
        const auto use = [&](const OresVmGuestKind& runs, const AttoVmKindContract& code, std::uint32_t number, const AttoVmKindContract& stored,
                             const AttoVmField* known, std::uint32_t count) {
            std::vector<std::uint8_t> input{static_cast<std::uint8_t>(number)};
            if (number > 255 || !describe_cells(stored, known, count, input) || input.size() > runs.scratch_bytes / 2) return;
            way.is = Way::Is::Rewrite;
            way.runs = &runs;
            way.migrate_at = code.migrate_at;
            way.input.bytes = std::move(input);
        };
        const auto block = [&](const AttoVmKindContract& code, const OresVmGuestKind& runs, bool downgrade, const AttoVmKindContract& other) {
            if (!code.migrate_at) return false;
            const auto wanted = by_name(other.fields, other.field_count);
            for (std::uint32_t i = 0; i < code.block_count; ++i) {
                const AttoVmBlock& one = code.blocks[i];
                if ((one.downgrade != 0) != downgrade || one.count != other.field_count ||
                    !std::all_of(one.others, one.others + one.count, [&](const AttoVmField& field) { return Core::has(wanted, field); }))
                    continue;
                use(runs, code, i + 1, other, one.others, one.count);
                return true; // nothing else takes the place of a block that is written for this
            }
            return false;
        };
        if (!from.migrate_at || !to.migrate_at) return way; // one of them does not say what its fields are
        if (block(to, next.kinds[kind], false, from) || block(from, old.kinds[kind], true, to)) return way;
        const auto before = by_name(from.fields, from.field_count);
        if (std::all_of(to.fields, to.fields + to.field_count, [&](const AttoVmField& field) { return field.has_literal || Core::has(before, field); }))
            use(next.kinds[kind], to, 0, from, to.fields, to.field_count); // no way if a field would get lost
        return way;
    }
    // For each kind that both versions have.
    static std::vector<Way> find_ways(const AttoVmGuestContract& had, const OresVmGuestModule& old, const AttoVmGuestContract& has,
                                      const OresVmGuestModule& next) {
        std::vector<Way> ways;
        ways.reserve(std::min(had.kind_count, has.kind_count));
        for (std::uint32_t kind = 0; kind < had.kind_count && kind < has.kind_count; ++kind) {
            ways.emplace_back();
            if (keeps_state(had.kinds[kind])) ways.back() = find_way(had, old, has, next, kind);
        }
        return ways;
    }

    // Whether the actors that this VM has now can go on with `next`, apart from the memory it takes.
    static bool fits_locked(const Vm& vm, const GuestVersion& next, const std::vector<Way>& ways, VmUpgradeResult& out) {
        const auto refuse = [&](Status status, std::uint32_t kind) { out.status = status; out.kind = kind; return false; };
        const AttoVmGuestContract& had = *vm.spec.contract;
        const AttoVmGuestContract& has = *next.contract;
        std::uint32_t changed = 0;
        if (!same_interface(had, *vm.spec.module, has, *next.module, changed)) return refuse(Status::InterfaceChanged, changed);
        for (const auto& actor : vm.actors) {
            if (!actor->live) continue;
            const std::uint32_t kind = actor->kind_index;
            if (needs_gone_kind(vm, *actor, has.kind_count)) return refuse(Status::InterfaceChanged, std::max(kind, has.kind_count));
            if (actor->service) { // the host does its work, and does not change with the guest
                if (!same_messages(had, has, kind)) return refuse(Status::InterfaceChanged, kind);
            } else if (!actor->left_behind && keeps_state(had.kinds[kind]) && ways[kind].is == Way::Is::None) {
                return refuse(Status::StateChanged, kind);
            }
        }
        return true;
    }

    // Rewrites the states that need it. No other turn runs until it returns, but the lock is not held all the time. Afterwards
    // `work` has the new states, or `out` says why not and nothing has changed.
    bool rewrite_states(const std::shared_ptr<Vm>& shared, const std::vector<Way>& ways, std::unique_lock<std::mutex>& lock,
                        std::chrono::steady_clock::time_point until, Rewrites& work, VmUpgradeResult& out) {
        Vm& vm = *shared;
        const auto refuse = [&](Status status, std::uint32_t kind) { out.status = status; out.kind = kind; return false; };
        std::uint64_t stored_bytes = 0, region_bytes = 0, instance_bytes = 0;
        for (std::uint32_t slot = 0; slot < vm.actors.size(); ++slot) {
            const Actor& actor = *vm.actors[slot];
            if (!actor.live || actor.service || actor.left_behind || ways[actor.kind_index].is != Way::Is::Rewrite) continue;
            const Way& way = ways[actor.kind_index];
            work.all.push_back({slot, actor.generation, actor.kind_index, &way, nullptr});
            stored_bytes += actor.kind->stored_bytes;
            region_bytes = std::max(region_bytes, region_bytes_of(*way.runs, 1));
            instance_bytes = std::max(instance_bytes, std::uint64_t{way.runs->instance_bytes} + way.runs->stored_bytes);
        }
        if (work.all.empty()) return true;
        const std::uint32_t first = work.all.front().kind;
        const auto room_left = [&] { return vm.spec.limits.heap_bytes - std::min(vm.spec.limits.heap_bytes, vm.instance_bytes); };
        if (region_bytes > kMaxActorBytes || stored_bytes > room_left()) return refuse(Status::HeapBudget, first);

        struct Charge { // the copies and the rooms count as the tenant's memory for as long as they exist
            Vm& vm;
            Rewrites& work;
            std::uint64_t bytes = 0;
            void add(std::uint64_t more) { bytes += more; vm.instance_bytes += more; }
            ~Charge() {
                vm.rewrites = nullptr;
                vm.instance_bytes -= bytes;
                for (const auto& room : work.rooms) { // clean, and its place in the list is reserved
                    vm.free_regions.find(room->region_bytes)->second.push_back(room->region);
                    vm.used -= room->region_bytes;
                }
                work.rooms.clear();
                work.idle.clear();
            }
        } charge{vm, work};
        charge.add(stored_bytes);
        for (Rewrites::One& one : work.all) {
            const Actor& actor = *vm.actors[one.slot];
            one.stored.reset(new std::uint8_t[actor.kind->stored_bytes]);
            std::memcpy(one.stored.get(), actor.instance.get() + actor.kind->instance_bytes, actor.kind->stored_bytes);
        }
        const std::size_t most = std::min<std::size_t>({vm.spec.limits.max_parallel_turns, limits.carriers, work.all.size()});
        work.rooms.reserve(most);
        work.idle.reserve(most);
        auto& regions = vm.free_regions[static_cast<std::uint32_t>(region_bytes)];
        regions.reserve(regions.size() + vm.actors.size() + most);
        while (work.rooms.size() < most && instance_bytes <= room_left()) {
            auto room = std::make_unique<Actor>();
            room->rewrites = true;
            room->instance.reset(new std::uint8_t[instance_bytes]());
            room->region_bytes = static_cast<std::uint32_t>(region_bytes);
            if (!allocate_region_locked(vm, room->region_bytes, room->region)) break;
            charge.add(instance_bytes);
            work.idle.push_back(room.get());
            work.rooms.push_back(std::move(room));
        }
        if (work.rooms.empty()) return refuse(Status::HeapBudget, first);

        vm.rewrites = &work;
        // The carriers use `work`, so whatever happens, this waits until they have left it.
        const auto left = [&] { return !work.running() && (work.stopped || work.next == work.all.size()); };
        const auto ended = [&] { return vm.current_phase() != Phase::Running; };
        try {
            schedule_locked(shared);
        } catch (...) { // out of memory. Nobody was told, or whoever was finds nothing to do.
            work.stopped = true;
        }
        vm.idle.wait_until(lock, until, [&] { return left() || ended(); });
        const bool in_time = left();
        if (!in_time) {
            stop_rewrites_locked(vm);
            vm.idle.wait(lock, left);
        }
        if (ended()) return refuse(Status::NotRunning, 0);
        if (work.failed) return refuse(Status::GuestError, work.failed->kind);
        if (!in_time) return refuse(Status::Busy, 0);
        return work.next == work.all.size() || refuse(Status::HeapBudget, first);
    }

    // No turn of this VM runs. Either all of its actors move, or nothing has changed.
    void switch_code_locked(Vm& vm, GuestVersion& next, const std::vector<Way>& ways, const Rewrites& work, VmUpgradeResult& out) {
        if (!fits_locked(vm, next, ways, out)) return;
        const auto refuse = [&](Status status, std::uint32_t kind) { out.status = status; out.kind = kind; };
        const AttoVmGuestContract& had = *vm.spec.contract;

        std::vector<Move> moves;
        moves.reserve(vm.live_actors);
        std::uint64_t instance_bytes = vm.instance_bytes;
        std::size_t left = 0;
        bool newly_left = false;
        struct Undo { // gives back the regions of an upgrade that did not happen. Nobody has written to them.
            Vm& vm;
            std::vector<Move>& moves;
            bool done = false;
            ~Undo() {
                if (done) return;
                for (const Move& move : moves) {
                    if (!move.new_region) continue;
                    vm.free_regions.find(move.region_bytes)->second.push_back(move.region);
                    vm.used -= move.region_bytes;
                }
            }
        } undo{vm, moves};
        for (std::uint32_t slot = 0; slot < vm.actors.size(); ++slot) {
            const Actor& actor = *vm.actors[slot];
            if (!actor.live || actor.service) continue;
            const std::uint32_t index = actor.kind_index;
            if (actor.left_behind || !keeps_state(had.kinds[index])) {
                ++left;
                newly_left = newly_left || !actor.left_behind;
                continue;
            }
            const OresVmGuestKind& to = next.module->kinds[index];
            moves.emplace_back();
            Move& move = moves.back();
            move.slot = slot;
            move.lanes = lanes_of(vm, to);
            const std::uint64_t wanted = region_bytes_of(to, move.lanes);
            instance_bytes = instance_bytes - actor.kind->instance_bytes + to.instance_bytes;
            if (wanted > kMaxActorBytes || instance_bytes > vm.spec.limits.heap_bytes) return refuse(Status::HeapBudget, index);
            move.region = actor.region;
            move.region_bytes = static_cast<std::uint32_t>(wanted);
            if (to.instance_bytes != actor.kind->instance_bytes)
                move.instance.reset(new std::uint8_t[std::size_t{to.instance_bytes} + to.stored_bytes]());
            if (to.heap_bytes) move.heap_allocator = std::make_unique<ActorSlabHeap32>(to.heap_bytes);
            if (move.region_bytes != actor.region_bytes) {
                reserve_free_region(vm, actor.region_bytes);
                reserve_free_region(vm, move.region_bytes);
                if (!allocate_region_locked(vm, move.region_bytes, move.region)) return refuse(Status::HeapBudget, index);
                move.new_region = true;
            }
        }
        if (newly_left) vm.old_code.reserve(vm.old_code.size() + 1);

        // Nothing from here on can fail.
        undo.done = true;
        for (Move& move : moves) {
            Actor& actor = *vm.actors[move.slot];
            const OresVmGuestKind& to = next.module->kinds[actor.kind_index];
            revoke_actor_fs_locked(actor);
            actor.fs_incarnation = internal::next_fs_incarnation(actor.fs_incarnation);
            // An actor that was spawned while the states were rewritten is not among them. It had no turn, and has stored nothing.
            const Rewrites::One* const rewritten = work.of(move.slot, actor.generation);
            if (move.instance) {
                const std::uint8_t* const had_stored = actor.instance.get() + actor.kind->instance_bytes;
                std::memcpy(move.instance.get() + to.instance_bytes, rewritten ? rewritten->stored.get() : had_stored, to.stored_bytes);
                actor.instance = std::move(move.instance);
            } else if (rewritten) {
                std::memcpy(actor.instance.get() + to.instance_bytes, rewritten->stored.get(), to.stored_bytes);
            }
            if (move.new_region) {
                std::memset(vm.cage + actor.region, 0, actor.region_bytes);
                vm.free_regions.find(actor.region_bytes)->second.push_back(actor.region);
                vm.used -= actor.region_bytes;
                actor.region = move.region;
                actor.region_bytes = move.region_bytes;
            }
            actor.heap_allocator = std::move(move.heap_allocator);
            if (actor.heap_allocator) actor.heap_allocator->bind(vm.cage, actor.region + to.state_bytes);
            actor.kind = &to;
            actor.waits_at = next.contract->kinds[actor.kind_index].waits_at;
            actor.lanes = move.lanes;
            actor.recent_failures_ns.clear(); // those were failures of the old code
            actor.stale = true;
        }
        for (auto& actor : vm.actors) {
            if (!actor->live) continue;
            if (actor->service) actor->service->kind.scratch_bytes = next.module->kinds[actor->kind_index].scratch_bytes;
            else if (!actor->left_behind && !keeps_state(had.kinds[actor->kind_index])) {
                actor->left_behind = true;
                actor->left_kinds = had.kind_count;
            }
        }
        vm.instance_bytes = instance_bytes;
        if (newly_left) vm.old_code.push_back(vm.spec.module_owner);
        vm.checks_mail = vm.checks_mail || !same_messages(had, *next.contract);
        vm.spec.module = next.module;
        vm.spec.contract = next.contract;
        vm.spec.module_owner.swap(next.module_owner); // the old code goes with `next`, once the lock is released
        for (const Move& move : moves)
            if (move.lanes > 1) take_over(vm, *vm.actors[move.slot]); // its next turns can start side by side
        out.status = Status::Ok;
        out.switched = moves.size();
        out.left = left;
        out.code_generation = ++vm.code_generation;
        out.good_turns = vm.good_turns;
        out.failures = vm.actor_restarts + vm.actors_terminated;
    }

    // ------------------------------------------------------ what a turn holds until it commits

    static bool commits(const Carrier& c) { return (c.actor->kind->flags & ORES_VM_KIND_COMMITS) != 0; }

    // The target if it is still the one that the message was accepted for.
    Actor* settle_place_locked(Vm& vm, const Mail& mail, std::uint32_t& slot) {
        Actor* actor = resolve_actor_locked(vm, mail.target, &slot);
        if (actor) --actor->reserved;
        return actor;
    }

    void publish_held_locked(const std::shared_ptr<Vm>& shared, Held& held) {
        Vm& vm = *shared;
        while (!held.sends.empty()) {
            std::uint32_t slot = 0;
            Actor* actor = settle_place_locked(vm, held.sends.front(), slot);
            if (actor) {
                actor->mailbox.splice(actor->mailbox.end(), held.sends, held.sends.begin());
                try {
                    make_ready_locked(shared, slot);
                } catch (...) { // out of memory. Its next message wakes it, and the rest of these must still arrive.
                }
            } else { // it was terminated in the meantime, as a message already in its mailbox would have seen
                refund_mail_locked(vm, held.sends.front().bytes.size());
                --vm.inflight;
                ++vm.mail_abandoned;
                held.sends.pop_front();
            }
        }
        held.spawned.clear();
        for (const std::uint64_t ref : held.stops) {
            std::uint32_t slot = 0;
            Actor* actor = resolve_actor_locked(vm, ref, &slot);
            if (actor && !actor->stopping) stop_locked(vm, *actor, slot);
        }
        held.stops.clear();
    }

    // The turn ended without a commit, or asked for more after its last one. None of it happened.
    void drop_held_locked(const std::shared_ptr<Vm>& shared, Held& held) {
        Vm& vm = *shared;
        const Phase phase = vm.current_phase();
        const bool alive = phase == Phase::Running || phase == Phase::Quiescing; // else fail() has settled all but the quota
        for (Mail& mail : held.sends) {
            refund_mail_locked(vm, mail.bytes.size());
            if (!alive) continue;
            --vm.inflight;
            std::uint32_t slot = 0;
            Actor* actor = settle_place_locked(vm, mail, slot);
            if (actor) release_if_done_locked(vm, *actor, slot);
        }
        if (alive) {
            for (const std::uint64_t ref : held.spawned) { // nobody else was ever told about it
                std::uint32_t slot = 0;
                Actor* actor = resolve_actor_locked(vm, ref, &slot);
                if (actor && !actor->stopping) stop_locked(vm, *actor, slot);
            }
        }
        held.sends.clear();
        held.spawned.clear();
        held.stops.clear();
    }

    // Guests choose `ref`. Use the slot this returns, never the bits of `ref`, to index anything after.
    Actor* resolve_actor_locked(Vm& vm, std::uint64_t ref, std::uint32_t* resolved_slot = nullptr) {
        const auto chosen = static_cast<std::uint32_t>(ref);
        const std::uint64_t slots = vm.actors.size();
        if (!ORES_VM_HOST_CHECK(chosen < slots)) return nullptr;
        const auto slot = static_cast<std::uint32_t>(internal::clamp_index(chosen, slots));
        if (resolved_slot) *resolved_slot = slot;
        Actor* actor = vm.actors[slot].get();
        const auto generation = static_cast<std::uint32_t>((ref & ~(std::uint64_t{1} << 63)) >> 32);
        if (!actor->live || actor->generation != generation) return nullptr;
        return actor;
    }

    // --------------------------------------------------------------- host API

    // Guest code runs with in_guest set. Host code must clear it, so that a fault in the host
    // is treated as the host bug it is, and so that an interrupt defers to the way back.
    //
    // Host calls run on the guest's stack, and a guest chooses how deep that is. So running out
    // of stack here is the guest's doing, and must not reach host code, where it would be fatal
    // for every tenant. in_guest is still set, so if these frames touch the guard that is
    // contained as well.
    // Scheduler-only authority. No guest-supplied tenant/actor numbers, base
    // pointers or bearer tokens may enter this path. ABI v5 stays disabled.
    static bool authenticated_fs_turn(const Carrier* c) noexcept {
        if (!c || c != t_carrier || !c->core || !c->vm || !(*c->vm) ||
            !c->actor || !c->actor->kind || !c->in_guest) return false;
        const Vm& vm = **c->vm;
        const Actor& actor = *c->actor;
        const Phase phase = vm.current_phase();
        if (phase != Phase::Running && phase != Phase::Quiescing) return false;
        const std::uint64_t seq = c->turn_seq.load(std::memory_order_seq_cst);
        if (seq != c->current_seq ||
            c->abort_seq.load(std::memory_order_acquire) == seq) return false;
        const std::uint64_t scratch = scratch_offset(actor, c->lane);
        if (scratch > UINT32_MAX) return false;
        const internal::FsTurnAuth live{vm.generation,
            (std::uint64_t{actor.generation} << 32) | c->actor_slot,
            actor.fs_incarnation, seq, actor.region, actor.region_bytes,
            static_cast<std::uint32_t>(scratch), actor.kind->scratch_bytes};
        return internal::same_fs_turn(c->fs_turn, live);
    }

    static Carrier* host_enter() {
        Carrier* c = t_carrier;
        if (!authenticated_fs_turn(c)) {
            if (!c || !c->in_guest) return nullptr; // not called from a turn
            // This turn is being stopped: its VM has ended, or its own stop signal is on the way. End
            // here. Refusing the call would let the guest act on a failure that never happened, and
            // even finish its turn that way.
            c->in_guest = 0;
            c->fault_address = 0;
            c->trap_reason = FailReason::HostKill;
            siglongjmp(c->resume, 1);
        }
        const auto sp = reinterpret_cast<std::uintptr_t>(__builtin_frame_address(0));
        if (sp < lowest_stack(c) + kHostCallStackBytes) {
            c->in_guest = 0;
            c->fault_address = 0;
            c->trap_reason = FailReason::StackOverflow;
            siglongjmp(c->resume, 1);
        }
        c->in_guest = 0;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return c;
    }
    static void host_leave(Carrier* c) {
        if (c->abort_seq.load(std::memory_order_acquire) == c->turn_seq.load(std::memory_order_acquire)) {
            c->trap_reason = FailReason::HostKill;
            siglongjmp(c->resume, 1);
        }
        c->in_guest = 1;
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }

    // The C ABI still returns direct Offset32 values. All allocation state
    // lives in a preallocated, trusted actor-private bitmap sidecar; guests
    // cannot poison free-list links, double-free a currently free slab slot,
    // or force host allocation from the alloc/free hot path. This is NOT a
    // generational capability ABI: stale offsets after reuse are gated by
    // compiler ownership/lifetime analysis until a separately versioned ABI.
    static std::uint32_t alloc_impl(Vm&, Actor& actor, std::uint32_t bytes,
                                    std::uint32_t alignment) noexcept {
        if (!actor.heap_allocator) return 0;
        std::unique_lock<std::mutex> lock(actor.heap_mutex, std::defer_lock);
        if (actor.lanes > 1) lock.lock();
        return actor.heap_allocator->allocate(bytes, alignment);
    }
    static int free_impl(Vm&, Actor& actor, std::uint32_t offset,
                         std::uint32_t bytes, std::uint32_t alignment) noexcept {
        if (!actor.heap_allocator) return 0;
        std::unique_lock<std::mutex> lock(actor.heap_mutex, std::defer_lock);
        if (actor.lanes > 1) lock.lock();
        return actor.heap_allocator->release(offset, bytes, alignment) ? 1 : 0;
    }

    // Host calls run on the guest's stack, under a C frame. No exception may cross it.
    static std::uint32_t host_alloc(std::uint32_t bytes, std::uint32_t alignment) {
        Carrier* c = host_enter();
        if (!c) return 0;
        const std::uint32_t result = alloc_impl(**c->vm, *c->actor, bytes, alignment);
        host_leave(c);
        return result;
    }

    static int host_free(std::uint32_t offset, std::uint32_t bytes, std::uint32_t alignment) {
        Carrier* c = host_enter();
        if (!c) return 0;
        int result = 0;
        try {
            result = free_impl(**c->vm, *c->actor, offset, bytes, alignment);
        } catch (...) {
        }
        host_leave(c);
        return result;
    }

    // Does a held stop name this actor? Then it takes no more messages from the turn that stops it.
    bool stop_held_locked(Vm& vm, const Held& held, const Actor* actor) {
        return std::any_of(held.stops.begin(), held.stops.end(), [&](std::uint64_t ref) { return resolve_actor_locked(vm, ref) == actor; });
    }

    int send_impl(Carrier& c, std::uint64_t target, std::uint32_t offset, std::uint32_t length) {
        const std::shared_ptr<Vm>& shared = *c.vm;
        Vm& vm = *shared;
        std::lock_guard<std::mutex> lock(vm.mutex);
        if (vm.current_phase() != Phase::Running || c.actor->rewrites) return 0;
        // ~kind names a service. No reference is that large: its low half is a slot.
        if (const std::uint64_t kind = ~target, count = vm.services.size(); kind < count) {
            target = vm.services[internal::clamp_index(kind, count)];
            if (!target || !resolve_actor_locked(vm, target)) return 0; // 0 would be the first actor
            return deliver_locked(c, shared, target, offset, length) ? 1 : -1;
        }
        return deliver_locked(c, shared, target, offset, length);
    }

    int deliver_locked(Carrier& c, const std::shared_ptr<Vm>& shared, std::uint64_t target, std::uint32_t offset, std::uint32_t length) {
        Vm& vm = *shared;
        if (length > vm.spec.limits.max_payload_bytes) return 0;
        // The host is about to read these bytes with faults fatal, so the range must be mapped:
        // above the unmapped first page, and within what is committed, which never shrinks here.
        if (length != 0 && (offset < page_size() || std::uint64_t{offset} + length > vm.committed)) return 0;
        std::uint32_t slot = 0;
        Actor* actor = resolve_actor_locked(vm, target, &slot);
        if (!actor || actor->stopping || actor->mailbox.size() + actor->reserved >= vm.spec.limits.mailbox_capacity ||
            vm.inflight >= vm.spec.limits.max_inflight ||
            length > mail_capacity(*actor->kind, vm.spec.limits) || stop_held_locked(vm, c.held, actor))
            return 0;
        std::list<Mail> mail(1);
        mail.front().bytes.assign(vm.cage + offset, vm.cage + offset + length);
        // The copy is checked, because another turn of the guest can write to the original.
        if (takes_locked(vm, *actor, mail.front().bytes.data(), length) != Status::Ok) return 0;
        mail.front().target = target;
        mail.front().sender = (std::uint64_t{c.actor->generation} << 32) | c.actor_slot;
        mail.front().sender_kind = c.actor->kind_index;
        if (!charge_mail_locked(vm, length)) return 0;
        ++vm.inflight;
        if (commits(c)) {
            ++actor->reserved;
            c.held.sends.splice(c.held.sends.end(), mail);
        } else {
            actor->mailbox.splice(actor->mailbox.end(), mail);
            make_ready_locked(shared, slot);
        }
        return 1;
    }

    static int host_send(std::uint64_t target, std::uint32_t offset, std::uint32_t length) {
        Carrier* c = host_enter();
        if (!c) return 0;
        int result = 0;
        try {
            result = static_cast<Core*>(c->core)->send_impl(*c, target, offset, length);
        } catch (...) { // out of memory is this guest's refusal, not the process's end
        }
        host_leave(c);
        return result;
    }

    std::uint64_t spawn_impl(Carrier& c, std::uint32_t kind) {
        const std::shared_ptr<Vm>& shared = *c.vm;
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (shared->current_phase() != Phase::Running || c.actor->rewrites) return 0;
        if (commits(c)) c.held.spawned.reserve(c.held.spawned.size() + 1); // can throw, so before anything happened
        std::uint64_t ref = 0;
        if (spawn_locked(shared, kind, ref) != Status::Ok) return 0;
        if (commits(c)) c.held.spawned.push_back(ref);
        return ref | (std::uint64_t{1} << 63); // so slot 0, generation 0 is not the failure value
    }

    static std::uint64_t host_spawn(std::uint32_t kind) {
        Carrier* c = host_enter();
        if (!c) return 0;
        std::uint64_t result = 0;
        try {
            result = static_cast<Core*>(c->core)->spawn_impl(*c, kind);
        } catch (...) {
        }
        host_leave(c);
        return result;
    }

    int stop_impl(Carrier& c, std::uint64_t target) {
        const std::shared_ptr<Vm>& shared = *c.vm;
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (shared->current_phase() != Phase::Running || c.actor->rewrites) return 0;
        std::uint32_t slot = 0;
        Actor* actor = resolve_actor_locked(*shared, target, &slot);
        if (!actor || actor->stopping || actor->service || stop_held_locked(*shared, c.held, actor)) return 0;
        if (commits(c)) c.held.stops.push_back(target);
        else stop_locked(*shared, *actor, slot);
        return 1;
    }

    // The bytes are the guest's own, but where they are is checked: an offset is all it can choose.
    void commit_impl(Carrier& c, std::uint32_t stored_offset, std::uint32_t value) {
        const OresVmGuestKind& kind = *c.actor->kind;
        if (!commits(c) || stored_offset % sizeof value || kind.stored_bytes < sizeof value ||
            stored_offset > kind.stored_bytes - sizeof value) return;
        const std::shared_ptr<Vm>& shared = *c.vm;
        auto* const word = reinterpret_cast<std::uint32_t*>(c.actor->instance.get() + kind.instance_bytes +
            internal::clamp_index(stored_offset, std::uint64_t{kind.stored_bytes} - sizeof value + 1));
        if (c.held.empty() && !c.actor->waits_at) { // nothing that has to happen together
            __atomic_store_n(word, value, __ATOMIC_RELEASE);
            return;
        }
        std::lock_guard<std::mutex> lock(shared->mutex);
        const Phase phase = shared->current_phase();
        if (phase != Phase::Running && phase != Phase::Quiescing) return; // it has ended, and this turn with it
        __atomic_store_n(word, value, __ATOMIC_RELEASE);
        if (const std::uint32_t at = c.actor->waits_at) {
            std::uint16_t waits = 0;
            std::memcpy(&waits, c.actor->instance.get() + kind.instance_bytes + at + (value & 1) * sizeof waits, sizeof waits);
            set_waits_locked(*shared, *c.actor, waits);
        }
        publish_held_locked(shared, c.held);
    }

    static void host_commit(std::uint32_t stored_offset, std::uint32_t value) {
        Carrier* c = host_enter();
        if (!c) return;
        try {
            static_cast<Core*>(c->core)->commit_impl(*c, stored_offset, value);
        } catch (...) { // nothing in there lets one out
        }
        host_leave(c);
    }

    static int host_stop(std::uint64_t target) {
        Carrier* c = host_enter();
        if (!c) return 0;
        int result = 0;
        try {
            result = static_cast<Core*>(c->core)->stop_impl(*c, target);
        } catch (...) {
        }
        host_leave(c);
        return result;
    }

    static std::uint32_t mail_capacity(const OresVmGuestKind& kind, const VmLimits& limits) {
        // Input shares scratch with output. Half each keeps a reply possible.
        return std::min(kind.scratch_bytes / 2, limits.max_payload_bytes);
    }

    // -------------------------------------------------------------- lifecycle

    // Stop the VM's carriers wherever they are, or only those in one actor. Signals carry the targeted sequence, so one
    // arriving late is ignored, and the watchdog repeats them until the turn has ended.
    void interrupt_carriers(std::uint64_t generation, std::uint64_t only_actor = kEveryActor) {
        for (auto& owned : carriers) {
            Carrier& c = *owned;
            const std::uint64_t seq = c.turn_seq.load(std::memory_order_seq_cst);
            if (!(seq & 1) || c.vm_generation.load(std::memory_order_seq_cst) != generation) continue;
            if (only_actor != kEveryActor && c.actor_ref.load(std::memory_order_seq_cst) != only_actor) continue;
            if (c.turn_seq.load(std::memory_order_seq_cst) != seq) continue;
            request_abort(c, seq);
            pthread_kill(c.thread, kInterruptSignal);
            kills_delivered.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void fail(const std::shared_ptr<Vm>& vm, FailReason reason, std::uint64_t fault_offset) {
        std::deque<Mail> doomed;
        {
            std::lock_guard<std::mutex> lock(vm->mutex);
            const Phase phase = vm->current_phase();
            if (phase == Phase::Failed || phase == Phase::Stopped) return;
            vm->phase.store(static_cast<int>(Phase::Failed), std::memory_order_seq_cst);
            vm->terminal.reason = reason;
            vm->terminal.fault_offset = fault_offset;
            for (auto& actor : vm->actors) {
                revoke_actor_fs_locked(*actor);
                for (auto& mail : actor->mailbox) {
                    refund_mail_locked(*vm, mail.bytes.size());
                    doomed.push_back(std::move(mail));
                }
                actor->mailbox.clear();
                actor->queued = false;
            }
            vm->ready.clear();
            vm->inflight = 0;
            vm->idle.notify_all();
        }
        for (auto& mail : doomed) {
            if (!mail.listener) continue;
            TurnResult r;
            r.status = Status::TenantFailed;
            mail.listener->done(std::move(r));
        }
        interrupt_carriers(vm->generation);
        maybe_retire(vm);
    }

    // The cage goes away only when no carrier can still be inside it.
    void maybe_retire(const std::shared_ptr<Vm>& vm) {
        {
            std::lock_guard<std::mutex> lock(vm->mutex);
            if (vm->retired || vm->running != 0) return;
            const Phase phase = vm->current_phase();
            if (phase == Phase::Quiescing) {
                if (vm->inflight != 0) return;
                vm->phase.store(static_cast<int>(Phase::Stopped), std::memory_order_seq_cst);
            } else if (phase != Phase::Failed) {
                return;
            }
            vm->retired = true;
        }
        munmap(vm->cage, kCageBytes);
        vm->cage = nullptr;
        VmTerminal terminal = vm->terminal;
        terminal.phase = vm->current_phase();
        terminal.generation = vm->generation;
        {
            std::lock_guard<std::mutex> lock(vm->mutex);
            terminal.actor_restarts = vm->actor_restarts;
            terminal.mail_lost = vm->mail_lost;
            terminal.actors_terminated = vm->actors_terminated;
            terminal.mail_abandoned = vm->mail_abandoned;
            terminal.turns = vm->turns;
            terminal.good_turns = vm->good_turns;
            terminal.cpu_ns = vm->cpu_ns.load(std::memory_order_relaxed);
        }
        {
            std::lock_guard<std::mutex> lock(registry_mutex);
            admitted_heap -= vm->spec.limits.heap_bytes;
            by_generation.erase(vm->generation);
            auto it = by_id.find(vm->spec.tenant_id);
            if (it != by_id.end() && it->second == vm) by_id.erase(it);
        }
        vm->closed_promise.set_value(terminal);
    }

    void watchdog_main() {
        while (!watchdog_stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            const std::uint64_t now = now_ns();
            release_backoffs(now);
            for (auto& owned : carriers) {
                Carrier& c = *owned;
                const std::uint64_t seq = c.turn_seq.load(std::memory_order_seq_cst);
                if (!(seq & 1)) continue;
                if (c.abort_seq.load(std::memory_order_seq_cst) == seq) {
                    // Already targeted and still inside: it may have been in a host call.
                    pthread_kill(c.thread, kInterruptSignal);
                    continue;
                }
                // A deadline counts the CPU this turn has used. On a host short of CPU, whether
                // from another tenant or anything else, a turn that is merely waiting for a core
                // has done nothing wrong. The wall clock remains as a backstop, far out.
                std::uint64_t cpu = 0;
                const bool have_cpu = thread_cpu_ns(c.thread, cpu);
                if (c.watched_seq != seq) {
                    c.watched_seq = seq;
                    c.watched_cpu_start_ns = cpu;
                }
                const std::uint64_t deadline_ns = c.deadline_ms.load(std::memory_order_relaxed) * 1000000;
                const std::uint64_t started = c.started_ns.load(std::memory_order_relaxed);
                const std::uint64_t wall = now > started ? now - started : 0;
                if (wall < deadline_ns) continue;
                const bool cpu_spent = have_cpu && cpu - c.watched_cpu_start_ns >= deadline_ns;
                if (have_cpu && !cpu_spent && wall < deadline_ns * kWallBackstopFactor) continue;
                const std::uint64_t generation = c.vm_generation.load(std::memory_order_seq_cst);
                if (c.turn_seq.load(std::memory_order_seq_cst) != seq) continue;
                if (c.restartable_turn.load(std::memory_order_relaxed)) {
                    // Stop this turn alone. If it was the last restart allowed, the carrier fails the
                    // VM on the way out. The sequence means a late signal cannot hit the next turn.
                    c.deadline_abort_seq.store(seq, std::memory_order_seq_cst);
                    request_abort(c, seq);
                    pthread_kill(c.thread, kInterruptSignal);
                    kills_delivered.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                std::shared_ptr<Vm> vm;
                {
                    std::lock_guard<std::mutex> lock(registry_mutex);
                    auto it = by_generation.find(generation);
                    if (it != by_generation.end()) vm = it->second;
                }
                if (vm) fail(vm, FailReason::TurnDeadline, 0);
            }
        }
    }

    void stop_carriers() {
        {
            std::lock_guard<std::mutex> lock(ready_mutex);
            stopping = true;
        }
        ready_cv.notify_all();
        for (auto& carrier : carriers) {
            if (carrier->started) pthread_join(carrier->thread, nullptr);
            if (carrier->stack) munmap(carrier->stack, kCarrierGuardBytes + limits.carrier_stack_bytes);
            if (carrier->signal_stack) munmap(carrier->signal_stack, kSignalStackBytes);
        }
        predictor_flush.stop(); // the processors are free for another host
    }

    std::shared_ptr<Vm> resolve(const std::shared_ptr<const void>& handle_root, const std::weak_ptr<void>& weak,
                                std::uint64_t generation, Status& status) const {
        if (handle_root != root) {
            status = Status::ForeignHandle;
            return nullptr;
        }
        auto locked = std::static_pointer_cast<Vm>(weak.lock());
        std::lock_guard<std::mutex> lock(registry_mutex);
        auto it = by_generation.find(generation);
        if (!locked || it == by_generation.end() || it->second != locked) {
            status = Status::StaleHandle;
            return nullptr;
        }
        status = Status::Ok;
        return locked;
    }
};

namespace {
struct PromiseListener final : TurnListener {
    std::promise<TurnResult> promise;
    void done(TurnResult result) noexcept override { promise.set_value(std::move(result)); }
};
} // namespace

const OresVmHostApi TenantVmHost::Core::api = {
    ORES_VM_GUEST_ABI_VERSION,
    ORES_VM_HOST_CALL(&Core::host_alloc),
    ORES_VM_HOST_CALL(&Core::host_free),
    ORES_VM_HOST_CALL(&Core::host_send),
    ORES_VM_HOST_CALL(&Core::host_spawn),
    ORES_VM_HOST_CALL(&Core::host_stop),
    ORES_VM_HOST_CALL(&trap_from_guest),
    ORES_VM_HOST_CALL(&Core::host_commit),
};

TenantVmHost::TenantVmHost(HostLimits limits) : core_(std::make_shared<Core>(limits)) {
    if (limits.carriers == 0 || limits.max_vms == 0 || limits.carrier_stack_bytes < 2 * kHostCallStackBytes)
        throw std::invalid_argument("TenantVmHost limits");
    install_handlers_once();
    Core* core = core_.get();

    const auto give_up = [core](const char* what) {
        core->stop_carriers(); // nothing else can be running yet, and Core must not outlive a carrier
        throw std::runtime_error(what);
    };
    const bool flushes = limits.predictor_flush != PredictorFlushMode::Off &&
                         core->predictor_flush.start(limits.predictor_flush_device, limits.carriers);
    for (std::uint32_t i = 0; i < limits.carriers; ++i) {
        auto carrier = std::make_unique<Carrier>();
        carrier->core = core;
        carrier->number = i;
        const std::size_t total = kCarrierGuardBytes + limits.carrier_stack_bytes;
        void* stack = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        void* signal_stack = mmap(nullptr, kSignalStackBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        carrier->stack = stack == MAP_FAILED ? nullptr : stack;
        carrier->signal_stack = signal_stack == MAP_FAILED ? nullptr : signal_stack;
        carrier->stack_guard_low = static_cast<std::uint8_t*>(carrier->stack);
        core->carriers.push_back(std::move(carrier));
        if (stack == MAP_FAILED || signal_stack == MAP_FAILED || mprotect(stack, kCarrierGuardBytes, PROT_NONE) != 0)
            give_up("TenantVmHost: carrier stack");
    }
    // Every Carrier exists before any thread can scan the array.
    for (auto& carrier : core->carriers) {
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setstack(&attributes, static_cast<std::uint8_t*>(carrier->stack) + kCarrierGuardBytes,
                              limits.carrier_stack_bytes);
        struct Start { Core* core; Carrier* carrier; };
        auto* start = new Start{core, carrier.get()};
        const int rc = pthread_create(&carrier->thread, &attributes, [](void* raw) -> void* {
            auto* s = static_cast<Start*>(raw);
            Core* c = s->core;
            Carrier* self = s->carrier;
            delete s;
            c->carrier_main(self);
            return nullptr;
        }, start);
        pthread_attr_destroy(&attributes);
        if (rc != 0) {
            delete start;
            give_up("TenantVmHost: carrier thread");
        }
        carrier->started = true;
    }
    for (auto& carrier : core->carriers) // the worst that any of them got
        core->core_scheduling = std::max(core->core_scheduling, carrier->alone.get_future().get());
    if (limits.core_scheduling == CoreSchedulingMode::Required && core->core_scheduling == CoreScheduling::Unavailable)
        give_up("TenantVmHost: core scheduling is unavailable");
    bool all_stay = flushes;
    if (flushes) {
        for (auto& carrier : core->carriers) all_stay &= carrier->stays.get_future().get();
        if (!all_stay) core->predictor_flush.stop(); // no carrier looks at it again before the first tenant is open
    }
    if (limits.predictor_flush == PredictorFlushMode::Required && !all_stay)
        give_up("TenantVmHost: predictor flushing is unavailable");
    core->watchdog = std::thread([core] { core->watchdog_main(); });
}

TenantVmHost::~TenantVmHost() {
    std::vector<std::shared_ptr<Vm>> remaining;
    {
        std::lock_guard<std::mutex> lock(core_->registry_mutex);
        for (auto& entry : core_->by_generation) remaining.push_back(entry.second);
    }
    for (auto& vm : remaining) {
        core_->fail(vm, FailReason::HostClosed, 0);
        vm->closed.wait();
    }
    core_->watchdog_stop.store(true);
    core_->watchdog.join();
    core_->stop_carriers();
}

CoreScheduling TenantVmHost::core_scheduling() const noexcept { return core_->core_scheduling; }
PredictorFlushing TenantVmHost::predictor_flushing() const noexcept {
    if (core_->limits.predictor_flush == PredictorFlushMode::Off) return PredictorFlushing::Off;
    return core_->predictor_flush.active() ? PredictorFlushing::Active : PredictorFlushing::Unavailable;
}
std::uint64_t TenantVmHost::predictor_flushes() const noexcept {
    return core_->predictor_flushes.load(std::memory_order_relaxed);
}

VmOpenResult TenantVmHost::open(VmSpec spec) {
    VmOpenResult out;
    const auto refuse = [&](Status status) { out.status = status; return out; };
    // A private mmap cage is not a hardware TEE. This host has no verified
    // hardware quote/TCB verifier, freshness binding or secret release. Deny
    // before allocation/tenant publication; never silently open a plain VM.
    if (spec.require_confidential_compute)
        return refuse(Status::ConfidentialComputeUnavailable);
    const VmLimits& l = spec.limits;
    if (!valid_tenant_id(spec.tenant_id) || !valid_module(spec.module) || l.heap_bytes == 0 ||
        l.heap_bytes > kAddressableBytes - (std::uint64_t{1} << 20) || l.max_actors == 0 ||
        l.mailbox_capacity == 0 || l.max_inflight == 0 || l.max_parallel_turns == 0 ||
        l.max_payload_bytes == 0 || l.max_reply_bytes == 0 || l.turn_deadline_ms == 0 ||
        l.restart_window_ms == 0 ||
        (l.actor_stack_bytes != 0 && (l.actor_stack_bytes < kMinActorStackBytes ||
                                      l.actor_stack_bytes > core_->most_actor_stack_bytes.load(std::memory_order_relaxed))))
        return refuse(Status::InvalidArgument);
    if (!handlers_are_ours()) return refuse(Status::SignalHandlerLost);

    auto vm = std::make_shared<Vm>();
    vm->spec = std::move(spec);
    vm->has_contract = Core::valid_contract(vm->spec.contract, *vm->spec.module);
    vm->closed = vm->closed_promise.get_future().share();
    {
        std::lock_guard<std::mutex> lock(core_->registry_mutex);
        // An id stays taken until its cage is gone, so a restart can never overlap the old VM.
        if (core_->by_id.count(vm->spec.tenant_id)) return refuse(Status::DuplicateTenant);
        if (core_->by_id.size() >= core_->limits.max_vms) return refuse(Status::TenantQuota);
        if (vm->spec.limits.heap_bytes > core_->limits.max_admitted_heap_bytes - core_->admitted_heap)
            return refuse(Status::HeapQuota);
        // Reserve only: no memory is committed and nothing is readable yet.
        void* cage = mmap(nullptr, kCageBytes, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
        if (cage == MAP_FAILED) return refuse(Status::OutOfAddressSpace);
        vm->cage = static_cast<std::uint8_t*>(cage);
        vm->committed = Core::page_size();
        vm->bump = Core::page_size();
        vm->generation = core_->next_generation++;
        core_->admitted_heap += vm->spec.limits.heap_bytes;
        core_->by_id.emplace(vm->spec.tenant_id, vm);
        core_->by_generation.emplace(vm->generation, vm);
    }
    out.status = Status::Ok;
    out.handle.root_ = core_->root;
    out.handle.vm_ = vm;
    out.handle.generation_ = vm->generation;
    out.handle.closed_ = vm->closed;
    return out;
}

VmSpawnResult TenantVmHost::spawn_actor(const VmHandle& handle, std::uint32_t kind) {
    VmSpawnResult out;
    Status status = Status::Ok;
    auto vm = core_->resolve(handle.root_, handle.vm_, handle.generation_, status);
    if (!vm) { out.status = status; return out; }
    std::lock_guard<std::mutex> lock(vm->mutex);
    if (vm->current_phase() != Phase::Running) { out.status = Status::NotRunning; return out; }
    std::uint64_t ref = 0;
    out.status = core_->spawn_locked(vm, kind, ref);
    if (out.status == Status::Ok) {
        out.actor.root_ = handle.root_;
        out.actor.vm_ = handle.vm_;
        out.actor.generation_ = handle.generation_;
        out.actor.ref_ = ref;
    }
    return out;
}

VmSpawnResult TenantVmHost::spawn_service(const VmHandle& handle, std::uint32_t kind, const ServiceQueue& queue, std::uint64_t token,
                                          std::shared_ptr<void> context, bool one_at_a_time) {
    VmSpawnResult out;
    Status status = Status::Ok;
    auto vm = core_->resolve(handle.root_, handle.vm_, handle.generation_, status);
    if (!vm) { out.status = status; return out; }
    auto service = std::make_shared<Service>();
    service->queue = queue.impl_;
    service->core = core_;
    service->root = core_->root;
    service->vm = vm;
    service->vm_generation = vm->generation;
    service->token = token;
    service->context = std::move(context);
    service->one_at_a_time = one_at_a_time;
    std::lock_guard<std::mutex> lock(vm->mutex);
    if (vm->current_phase() != Phase::Running) { out.status = Status::NotRunning; return out; }
    if (kind < vm->spec.module->kind_count && vm->services.size() <= kind) vm->services.resize(std::size_t{kind} + 1);
    std::uint64_t ref = 0;
    out.status = core_->spawn_locked(vm, kind, ref, service);
    if (out.status == Status::Ok) {
        vm->services[kind] = ref | (std::uint64_t{1} << 63);
        out.actor.root_ = handle.root_;
        out.actor.vm_ = handle.vm_;
        out.actor.generation_ = handle.generation_;
        out.actor.ref_ = ref;
    }
    return out;
}

ServiceQueue::ServiceQueue() : impl_(std::make_shared<Impl>()) {}
ServiceQueue::~ServiceQueue() { close(); }
void ServiceQueue::close() { impl_->close(); }

bool ServiceQueue::take(ServiceMail& out) {
    out.finish();
    for (;;) {
        const std::shared_ptr<Service> service = impl_->wait();
        if (!service) return false;
        const auto core = std::static_pointer_cast<TenantVmHost::Core>(service->core.lock());
        const std::shared_ptr<Vm> vm = service->vm.lock();
        if (!core || !vm) continue;
        std::lock_guard<std::mutex> lock(vm->mutex);
        const Phase phase = vm->current_phase();
        if (phase != Phase::Running && phase != Phase::Quiescing) continue;
        Actor* actor = core->resolve_actor_locked(*vm, service->ref);
        if (!actor || actor->mailbox.empty() || service->busy) continue;
        Mail& mail = actor->mailbox.front();
        out.payload = std::move(mail.bytes);
        out.charged_ = out.payload.size();
        out.token = service->token;
        out.context = service->context;
        out.service_ = service->ref;
        out.sender.root_ = service->root;
        out.sender.vm_ = vm;
        out.sender.generation_ = service->vm_generation;
        out.sender.ref_ = mail.sender;
        out.sender_kind = mail.sender_kind;
        out.core_ = core;
        out.vm_ = vm;
        actor->mailbox.pop_front();
        ++actor->reserved; // it keeps its place, its charge and its count until finish()
        service->busy = service->one_at_a_time;
        if (!actor->mailbox.empty() && !service->busy) impl_->add(service); // behind the others
        return true;
    }
}

ServiceMail& ServiceMail::operator=(ServiceMail&& other) noexcept {
    if (this == &other) return *this;
    finish();
    core_ = std::move(other.core_);
    vm_ = std::move(other.vm_);
    service_ = other.service_;
    charged_ = other.charged_;
    token = other.token;
    context = std::move(other.context);
    sender = std::move(other.sender);
    sender_kind = other.sender_kind;
    payload = std::move(other.payload);
    return *this;
}

// The request's place at its service.
template <class Core>
static void leave(Core& core, Vm& vm, std::uint64_t service) {
    std::uint32_t slot = 0;
    if (Actor* actor = core.resolve_actor_locked(vm, service, &slot)) {
        --actor->reserved;
        if (actor->service->busy) {
            actor->service->busy = false;
            if (!actor->mailbox.empty()) actor->service->queue->add(actor->service);
        }
        core.release_if_done_locked(vm, *actor, slot);
    }
}

Status ServiceMail::answer(std::vector<std::uint8_t> bytes) {
    const auto core = std::static_pointer_cast<TenantVmHost::Core>(core_);
    const auto vm = std::static_pointer_cast<Vm>(vm_);
    if (!core || !vm) return Status::InvalidArgument;
    std::list<Mail> mail(1);
    {
        std::lock_guard<std::mutex> lock(vm->mutex);
        const Phase phase = vm->current_phase();
        if (phase != Phase::Running && phase != Phase::Quiescing) return Status::NotRunning;
        std::uint32_t slot = 0;
        Actor* const actor = core->resolve_actor_locked(*vm, sender.ref_, &slot);
        if (!actor) return core->was_terminated_locked(*vm, sender.ref_) ? Status::ActorTerminated : Status::UnknownActor;
        if (actor->stopping && !actor->waits) return Status::ActorStopping;
        if (bytes.size() > TenantVmHost::Core::mail_capacity(*actor->kind, vm->spec.limits)) return Status::PayloadTooLarge;
        const Status takes = TenantVmHost::Core::takes_locked(*vm, *actor, bytes.data(), bytes.size(), actor->waits != 0);
        if (takes != Status::Ok) return takes;
        if (bytes.size() > charged_) {
            if (!core->charge_locked(*vm, bytes.size() - charged_)) return Status::Busy;
        } else {
            core->refund_locked(*vm, charged_ - bytes.size());
        }
        mail.front().bytes = std::move(bytes);
        try {
            core->deliver_answer_locked(vm, *actor, slot, mail);
        } catch (...) { // out of memory. Its next message wakes it.
        }
        leave(*core, *vm, service_);
    }
    core_.reset();
    vm_.reset();
    return Status::Ok;
}

void ServiceMail::finish() noexcept {
    const auto core = std::static_pointer_cast<TenantVmHost::Core>(std::move(core_));
    const auto vm = std::static_pointer_cast<Vm>(std::move(vm_));
    core_.reset();
    vm_.reset();
    if (!core || !vm) return;
    {
        std::lock_guard<std::mutex> lock(vm->mutex);
        core->refund_mail_locked(*vm, charged_);
        const Phase phase = vm->current_phase();
        if (phase != Phase::Running && phase != Phase::Quiescing) return; // fail() has settled the rest
        --vm->inflight;
        leave(*core, *vm, service_);
    }
    core->maybe_retire(vm);
}

std::future<TurnResult> TenantVmHost::call(const VmActor& ref, std::vector<std::uint8_t> payload) {
    auto promise = std::make_unique<PromiseListener>();
    auto future = promise->promise.get_future();
    std::unique_ptr<TurnListener> listener = std::move(promise);
    TurnResult refused;
    refused.status = start(ref, std::move(payload), listener);
    if (refused.status != Status::Ok) listener->done(std::move(refused));
    return future;
}

Status TenantVmHost::start(const VmActor& ref, std::vector<std::uint8_t> payload, std::unique_ptr<TurnListener>& listener) {
    Status status = Status::Ok;
    auto vm = core_->resolve(ref.root_, ref.vm_, ref.generation_, status);
    if (!vm) return status;
    std::lock_guard<std::mutex> lock(vm->mutex);
    if (vm->current_phase() != Phase::Running) return Status::NotRunning;
    Actor* actor = core_->resolve_actor_locked(*vm, ref.ref_);
    if (!actor) return core_->was_terminated_locked(*vm, ref.ref_) ? Status::ActorTerminated : Status::UnknownActor;
    if (actor->stopping) return Status::ActorStopping;
    if (actor->service) return Status::BadKind;
    if (payload.size() > Core::mail_capacity(*actor->kind, vm->spec.limits)) return Status::PayloadTooLarge;
    const Status takes = Core::takes_locked(*vm, *actor, payload.data(), payload.size());
    if (takes != Status::Ok) return takes;
    if (actor->mailbox.size() + actor->reserved >= vm->spec.limits.mailbox_capacity) return Status::MailboxFull;
    if (vm->inflight >= vm->spec.limits.max_inflight) return Status::Busy;
    actor->mailbox.emplace_back(); // before anything is charged, because it can throw
    if (!core_->charge_mail_locked(*vm, payload.size())) {
        actor->mailbox.pop_back();
        return Status::Busy;
    }
    actor->mailbox.back().bytes = std::move(payload);
    actor->mailbox.back().listener = std::move(listener);
    ++vm->inflight;
    core_->make_ready_locked(vm, static_cast<std::uint32_t>(ref.ref_));
    return Status::Ok;
}

Status TenantVmHost::bind_actor_fs_lifecycle(const VmActor& ref,
                                               const HostFsLifecycleBinding& binding) {
    // Host-only: the verifier compares a fully admitted service's immutable
    // actor owner with the identity resolved from this unforgeable VmActor.
    if (!binding.trusted_tenant_id || !binding.trusted_service ||
        !binding.matches || !binding.revoke) return Status::InvalidArgument;
    Status status = Status::Ok;
    auto vm = core_->resolve(ref.root_, ref.vm_, ref.generation_, status);
    if (!vm) return status;
    std::lock_guard<std::mutex> lock(vm->mutex);
    if (vm->current_phase() != Phase::Running) return Status::NotRunning;
    Actor* actor = core_->resolve_actor_locked(*vm, ref.ref_);
    if (!actor) return Status::UnknownActor;
    if (actor->stopping) return Status::ActorStopping;
    if (actor->running || actor->fs_lifecycle.revoke) return Status::Busy;
    if (!actor->fs_incarnation) return Status::NotRunning; // exhausted incarnation
    const HostFsActorIdentity owner{binding.trusted_tenant_id, vm->generation,
                                    ref.ref_, actor->fs_incarnation};
    if (!binding.matches(binding.trusted_service, owner)) return Status::InvalidArgument;
    actor->fs_bound_owner = owner;
    actor->fs_lifecycle = binding;
    return Status::Ok;
}

Status TenantVmHost::stop_actor(const VmActor& ref) {
    Status status = Status::Ok;
    auto vm = core_->resolve(ref.root_, ref.vm_, ref.generation_, status);
    if (!vm) return status;
    std::lock_guard<std::mutex> lock(vm->mutex);
    if (vm->current_phase() != Phase::Running) return Status::NotRunning;
    Actor* actor = core_->resolve_actor_locked(*vm, ref.ref_);
    if (!actor) return core_->was_terminated_locked(*vm, ref.ref_) ? Status::ActorTerminated : Status::UnknownActor;
    if (actor->stopping) return Status::ActorStopping;
    core_->stop_locked(*vm, *actor, static_cast<std::uint32_t>(ref.ref_));
    return Status::Ok;
}

VmUpgradeResult check_upgrade(const GuestVersion& from, const GuestVersion& to) {
    using Core = TenantVmHost::Core;
    VmUpgradeResult out;
    out.status = Status::NoContract;
    if (!valid_module(from.module) || !valid_module(to.module) || !Core::valid_contract(from.contract, *from.module) ||
        !Core::valid_contract(to.contract, *to.module))
        return out;
    out.status = Status::InterfaceChanged;
    if (!Core::same_interface(*from.contract, *from.module, *to.contract, *to.module, out.kind)) return out;
    out.status = Status::StateChanged;
    const std::vector<Way> ways = Core::find_ways(*from.contract, *from.module, *to.contract, *to.module);
    for (out.kind = 0; out.kind < ways.size(); ++out.kind)
        if (Core::keeps_state(from.contract->kinds[out.kind]) && ways[out.kind].is == Way::Is::None) return out;
    out.status = Status::Ok;
    out.kind = 0;
    return out;
}

VmUpgradeResult TenantVmHost::upgrade(const VmHandle& handle, GuestVersion next, std::chrono::milliseconds patience) {
    VmUpgradeResult out;
    if (t_carrier || !valid_module(next.module)) { // a carrier would wait for its own turn
        out.status = Status::InvalidArgument;
        return out;
    }
    auto vm = core_->resolve(handle.root_, handle.vm_, handle.generation_, out.status);
    if (!vm) return out;
    std::unique_lock<std::mutex> lock(vm->mutex);
    if (vm->current_phase() != Phase::Running) { out.status = Status::NotRunning; return out; }
    if (vm->held) { out.status = Status::Busy; return out; } // by another upgrade
    if (!Core::valid_contract(vm->spec.contract, *vm->spec.module) || !Core::valid_contract(next.contract, *next.module)) {
        out.status = Status::NoContract;
        return out;
    }
    struct Hold { // declared after the lock, so this runs with it
        Core& core;
        const std::shared_ptr<Vm>& vm;
        ~Hold() {
            Core::end_old_work_locked(*vm);
            vm->held = false;
            try {
                core.schedule_locked(vm);
            } catch (...) { // out of memory. Its next message wakes it.
            }
        }
    };
    vm->held = true;
    const Hold hold{*core_, vm};
    const auto until = std::chrono::steady_clock::now() +
                       std::clamp<std::chrono::milliseconds>(patience, std::chrono::milliseconds(0), std::chrono::hours(1));
    const auto quiet = [&] {
        const auto done = [&] { return vm->running == 0 && vm->due == 0 && vm->waiting == 0; };
        vm->idle.wait_until(lock, until, [&] { return done() || vm->current_phase() != Phase::Running; });
        out.status = vm->current_phase() != Phase::Running ? Status::NotRunning : done() ? Status::Ok : Status::Busy;
        return out.status == Status::Ok;
    };
    if (!quiet()) return out;
    try {
        // Both contracts stay as they are while the VM is held. The index of a kind is checked below, before it is used.
        const std::vector<Way> ways = Core::find_ways(*vm->spec.contract, *vm->spec.module, *next.contract, *next.module);
        // Asked now as well, so that nobody waits for an upgrade that cannot be.
        if (!Core::fits_locked(*vm, next, ways, out)) return out;
        core_->begin_old_work_locked(vm, *next.contract);
        if (vm->next || vm->waiting) {
            if (!quiet()) return out;
            if (!Core::fits_locked(*vm, next, ways, out)) return out; // it may have started actors
        }
        Rewrites work;
        if (!core_->rewrite_states(vm, ways, lock, until, work, out)) return out;
        core_->switch_code_locked(*vm, next, ways, work, out);
    } catch (const std::bad_alloc&) {
        out = {};
        out.status = Status::HeapBudget;
    }
    return out;
}

Status TenantVmHost::begin_shutdown(const VmHandle& handle) {
    Status status = Status::Ok;
    auto vm = core_->resolve(handle.root_, handle.vm_, handle.generation_, status);
    if (!vm) return status;
    {
        std::lock_guard<std::mutex> lock(vm->mutex);
        if (vm->current_phase() != Phase::Running) return Status::NotRunning;
        vm->phase.store(static_cast<int>(Phase::Quiescing), std::memory_order_seq_cst);
        vm->idle.notify_all();
        for (auto& actor : vm->actors) Core::revoke_actor_fs_locked(*actor);
    }
    core_->maybe_retire(vm);
    return Status::Ok;
}

Status TenantVmHost::kill(const VmHandle& handle) {
    Status status = Status::Ok;
    auto vm = core_->resolve(handle.root_, handle.vm_, handle.generation_, status);
    if (!vm) return status;
    core_->fail(vm, FailReason::HostKill, 0);
    return Status::Ok;
}

VmTerminal TenantVmHost::wait_closed(const VmHandle& handle) const {
    if (handle.root_ != core_->root || !handle.closed_.valid()) {
        VmTerminal terminal;
        terminal.detail = "foreign or empty handle";
        return terminal;
    }
    return handle.closed_.get();
}

VmSnapshot TenantVmHost::snapshot(const VmHandle& handle) const {
    VmSnapshot out;
    Status status = Status::Ok;
    auto vm = core_->resolve(handle.root_, handle.vm_, handle.generation_, status);
    out.status = status;
    if (!vm) return out;
    std::lock_guard<std::mutex> lock(vm->mutex);
    out.phase = vm->current_phase();
    out.generation = vm->generation;
    out.committed_bytes = vm->committed;
    out.used_bytes = vm->used;
    out.turns = vm->turns;
    out.good_turns = vm->good_turns;
    out.cpu_ns = vm->cpu_ns.load(std::memory_order_relaxed);
    out.live_actors = vm->live_actors;
    out.inflight = vm->inflight;
    out.running = vm->running;
    out.actor_restarts = vm->actor_restarts;
    out.mail_lost = vm->mail_lost;
    out.actors_terminated = vm->actors_terminated;
    out.mail_abandoned = vm->mail_abandoned;
    out.code_generation = vm->code_generation;
    out.upgrading = vm->held;
    return out;
}

HostStats TenantVmHost::stats() const {
    HostStats out;
    std::lock_guard<std::mutex> lock(core_->registry_mutex);
    out.live_vms = core_->by_id.size();
    out.admitted_heap_bytes = core_->admitted_heap;
    out.traps_contained = core_->traps_contained.load();
    out.kills_delivered = core_->kills_delivered.load();
    out.wild_accesses = core_->wild_accesses.load();
    out.queued_bytes = core_->queued_bytes.load();
    out.actor_restarts = core_->actor_restarts.load();
    return out;
}

} // namespace oreslang::runtime::vm
