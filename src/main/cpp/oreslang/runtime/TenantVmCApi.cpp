#include "oreslang/runtime/TenantVmCApi.h"
#include "oreslang/runtime/TenantVm.hpp"
#include "oreslang/runtime/TenantVmDeploy.hpp"
#include "oreslang/runtime/TenantVmFiles.hpp"
#include "oreslang/runtime/TenantVmGuestLoader.hpp"
#include "oreslang/runtime/TenantVmHttp.hpp"
#include "oreslang/runtime/TenantVmTypes.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

using namespace oreslang::runtime::vm;

struct OresVmCHost { TenantVmHost host; explicit OresVmCHost(HostLimits l) : host(l) {} };
struct OresVmCVm { VmHandle handle; };
struct OresVmCActor { VmActor actor; std::uint32_t kind = 0; };
struct OresVmCServices { ServiceQueue queue; };
struct OresVmCGuest { LoadedGuest guest; };
struct OresVmCTypes { std::shared_ptr<const ActorTypes> types; };
struct OresVmCFiles { TenantFiles files; };
struct OresVmCHttp { TenantHttp http; };
struct AttoVmCDeploy { TenantDeploy deploy; };

namespace {
struct TurnEnd {
    std::uint64_t token;
    TurnResult result;
};
struct TurnQueue {
    std::mutex mutex;
    std::condition_variable changed;
    std::list<std::unique_ptr<TurnEnd>> ends;
    std::uint64_t promised = 0; // turns whose end is not in `ends` yet
    bool closed = false;
    bool finished() const { return closed && promised == 0 && ends.empty(); }
};

// Allocates everything when the turn starts. A carrier then only links it in, which cannot fail.
class QueueListener final : public TurnListener {
public:
    QueueListener(std::shared_ptr<TurnQueue> queue, std::uint64_t token) : queue_(std::move(queue)) {
        end_.push_back(std::make_unique<TurnEnd>(TurnEnd{token, {}}));
    }
    void done(TurnResult result) noexcept override {
        end_.front()->result = std::move(result);
        {
            std::lock_guard<std::mutex> lock(queue_->mutex);
            queue_->ends.splice(queue_->ends.end(), end_);
            --queue_->promised;
        }
        queue_->changed.notify_one();
    }

private:
    std::shared_ptr<TurnQueue> queue_;
    std::list<std::unique_ptr<TurnEnd>> end_;
};
} // namespace

// Shared with the turns that still run, so that the host may free its queue before they end.
struct OresVmCQueue { std::shared_ptr<TurnQueue> queue = std::make_shared<TurnQueue>(); };

namespace {
// Other languages have these numbers compiled in. Renumbering the C++ enums must not compile.
constexpr std::int32_t code(Status s) { return static_cast<std::int32_t>(s); }
constexpr std::int32_t code(FailReason r) { return static_cast<std::int32_t>(r); }
#define SAME(c, cpp) static_assert(c == code(cpp), "the C API's numbers are frozen")
SAME(ORES_VM_C_OK, Status::Ok);
SAME(ORES_VM_C_INVALID_ARGUMENT, Status::InvalidArgument);
SAME(ORES_VM_C_DUPLICATE_TENANT, Status::DuplicateTenant);
SAME(ORES_VM_C_TENANT_QUOTA, Status::TenantQuota);
SAME(ORES_VM_C_HEAP_QUOTA, Status::HeapQuota);
SAME(ORES_VM_C_OUT_OF_ADDRESS_SPACE, Status::OutOfAddressSpace);
SAME(ORES_VM_C_STALE_HANDLE, Status::StaleHandle);
SAME(ORES_VM_C_FOREIGN_HANDLE, Status::ForeignHandle);
SAME(ORES_VM_C_NOT_RUNNING, Status::NotRunning);
SAME(ORES_VM_C_BUSY, Status::Busy);
SAME(ORES_VM_C_PAYLOAD_TOO_LARGE, Status::PayloadTooLarge);
SAME(ORES_VM_C_ACTOR_QUOTA, Status::ActorQuota);
SAME(ORES_VM_C_UNKNOWN_ACTOR, Status::UnknownActor);
SAME(ORES_VM_C_ACTOR_STOPPING, Status::ActorStopping);
SAME(ORES_VM_C_MAILBOX_FULL, Status::MailboxFull);
SAME(ORES_VM_C_HEAP_BUDGET, Status::HeapBudget);
SAME(ORES_VM_C_BAD_KIND, Status::BadKind);
SAME(ORES_VM_C_GUEST_ERROR, Status::GuestError);
SAME(ORES_VM_C_REPLY_TOO_LARGE, Status::ReplyTooLarge);
SAME(ORES_VM_C_TENANT_FAILED, Status::TenantFailed);
SAME(ORES_VM_C_HOST_CLOSED, Status::HostClosed);
SAME(ORES_VM_C_SIGNAL_HANDLER_LOST, Status::SignalHandlerLost);
SAME(ORES_VM_C_ACTOR_RESTARTED, Status::ActorRestarted);
SAME(ORES_VM_C_ACTOR_TERMINATED, Status::ActorTerminated);
SAME(ORES_VM_C_CONFIDENTIAL_COMPUTE_UNAVAILABLE, Status::ConfidentialComputeUnavailable);
SAME(ATTO_VM_C_NO_CONTRACT, Status::NoContract);
SAME(ATTO_VM_C_INTERFACE_CHANGED, Status::InterfaceChanged);
SAME(ATTO_VM_C_STATE_CHANGED, Status::StateChanged);
SAME(ORES_VM_C_REASON_NONE, FailReason::None);
SAME(ORES_VM_C_REASON_MEMORY_FAULT, FailReason::MemoryFault);
SAME(ORES_VM_C_REASON_WILD_ACCESS, FailReason::WildAccess);
SAME(ORES_VM_C_REASON_STACK_OVERFLOW, FailReason::StackOverflow);
SAME(ORES_VM_C_REASON_TRAP, FailReason::Trap);
SAME(ORES_VM_C_REASON_TURN_DEADLINE, FailReason::TurnDeadline);
SAME(ORES_VM_C_REASON_CPU_BUDGET, FailReason::CpuBudget);
SAME(ORES_VM_C_REASON_HOST_KILL, FailReason::HostKill);
SAME(ORES_VM_C_REASON_HOST_CLOSED, FailReason::HostClosed);
#undef SAME

void report(std::int32_t* status, Status value) { if (status) *status = code(value); }

OresVmCVm* open_vm(OresVmCHost* h, const char* tenant_id, const LoadedGuest& guest, const VmLimits& limits, std::int32_t* status) {
    auto out = std::make_unique<OresVmCVm>(); // first, so that no VM opens without a handle to end it
    VmSpec spec;
    spec.tenant_id = tenant_id;
    spec.module = guest.module;
    spec.module_owner = guest.owner;
    spec.contract = guest.contract;
    spec.limits = limits;
    VmOpenResult result = h->host.open(std::move(spec));
    report(status, result.status);
    if (result.status != Status::Ok) return nullptr;
    out->handle = std::move(result.handle);
    return out.release();
}

LoadedGuest only_module(const OresVmGuestModule* module) {
    LoadedGuest guest;
    guest.module = module;
    return guest;
}

VmLimits only_deadline(std::uint32_t turn_deadline_ms) {
    VmLimits limits;
    limits.turn_deadline_ms = turn_deadline_ms;
    return limits;
}

// Calls f(C field, C++ field) for every limit, so that the two directions cannot differ.
template <class C, class Cpp, class F>
void each_limit(C& c, Cpp& cpp, F f) {
#define LIMIT(name) static_assert(sizeof c.name == sizeof cpp.name, #name); f(c.name, cpp.name)
    LIMIT(heap_bytes);
    LIMIT(max_queued_bytes);
    LIMIT(cpu_budget_ms);
    LIMIT(max_actors);
    LIMIT(mailbox_capacity);
    LIMIT(max_inflight);
    LIMIT(max_parallel_turns);
    LIMIT(max_payload_bytes);
    LIMIT(max_reply_bytes);
    LIMIT(turn_deadline_ms);
    LIMIT(restart_budget);
    LIMIT(restart_window_ms);
    LIMIT(restart_backoff_ms);
#undef LIMIT
}
static_assert(sizeof(OresVmCLimits) == 64 && sizeof(OresVmCUsage) == 80 && sizeof(AttoVmCUpgrade) == 32, "other languages have these layouts compiled in");
static_assert(sizeof(VmLimits) == 72, "a new limit has to reach the C API too, in a new version of it");

VmLimits from_c(const OresVmCLimits& in) {
    VmLimits out;
    each_limit(in, out, [](const auto& from, auto& to) { to = from; });
    return out;
}

static_assert(sizeof(AttoVmCOpenOptions) == 96, "other languages have this layout compiled in");
std::optional<VmLimits> from_c(const AttoVmCOpenOptions& in) {
    for (const std::uint32_t value : in.reserved)
        if (value != 0) return std::nullopt;
    VmLimits out = from_c(in.limits);
    out.actor_stack_bytes = in.actor_stack_bytes;
    return out;
}

// Runs `make`, which returns text or bytes, and copies what it returned, or why it refused.
template <class F>
std::int32_t give(void* output, std::uint64_t capacity, std::uint64_t* length, F make) {
    if (length) *length = 0;
    if (!length || (!output && capacity)) return ORES_VM_C_VALUE_REFUSED;
    const auto copy = [&](const auto& from, std::int32_t result) {
        *length = from.size();
        if (from.size() > capacity) return static_cast<std::int32_t>(ORES_VM_C_VALUE_TOO_LONG);
        if (!from.empty()) std::memcpy(output, from.data(), from.size());
        return result;
    };
    try {
        return copy(make(), ORES_VM_C_VALUE_OK);
    } catch (const ValueRefused& refused) {
        try { return copy(std::string(refused.what()), ORES_VM_C_VALUE_REFUSED); } catch (...) {}
    } catch (...) { // out of memory, and then there is none for a reason either
    }
    *length = 0;
    return ORES_VM_C_VALUE_REFUSED;
}
std::string text(const char* from, std::uint64_t length) { return length ? std::string(from, length) : std::string(); }

template <class F>
OresVmCActor* spawn(std::uint32_t kind, std::int32_t* status, F start) {
    try {
        auto out = std::make_unique<OresVmCActor>();
        VmSpawnResult result = start();
        report(status, result.status);
        if (result.status != Status::Ok) return nullptr;
        out->actor = std::move(result.actor);
        out->kind = kind;
        return out.release();
    } catch (const ValueRefused&) {
        throw; // for who knows what to do with the reason
    } catch (...) {
        report(status, Status::HeapBudget);
        return nullptr;
    }
}

struct TakenMail {
    ServiceMail mail;
    OresVmCActor sender;
};
} // namespace

// No C++ exception may cross into a caller in another language.
extern "C" {

uint32_t ores_vm_c_api_version(void) { return ORES_VM_C_API_VERSION; }

OresVmCHost* ores_vm_c_host_new(uint32_t carriers, uint32_t max_vms) {
    HostLimits limits;
    limits.carriers = carriers;
    limits.max_vms = max_vms;
    try { return new OresVmCHost(limits); } catch (...) { return nullptr; }
}
void ores_vm_c_host_free(OresVmCHost* h) { delete h; }

OresVmCHost* atto_vm_c_host_new(const AttoVmCHostOptions* options) {
    if (!options || options->core_scheduling > ATTO_VM_C_CORE_SCHEDULING_REQUIRED ||
        options->predictor_flush > ATTO_VM_C_PREDICTOR_FLUSH_REQUIRED)
        return nullptr;
    for (const uint32_t unknown : options->reserved)
        if (unknown != 0) return nullptr;
    HostLimits limits;
    limits.carriers = options->carriers;
    limits.max_vms = options->max_vms;
    limits.core_scheduling = static_cast<CoreSchedulingMode>(options->core_scheduling);
    limits.predictor_flush = static_cast<PredictorFlushMode>(options->predictor_flush);
    try { return new OresVmCHost(limits); } catch (...) { return nullptr; }
}
int32_t atto_vm_c_core_scheduling(const OresVmCHost* h) {
    return h ? static_cast<int32_t>(h->host.core_scheduling()) : ATTO_VM_C_BESIDE_OFF;
}
int32_t atto_vm_c_predictor_flush(const OresVmCHost* h) {
    return h ? static_cast<int32_t>(h->host.predictor_flushing()) : ATTO_VM_C_PREDICTORS_OFF;
}
uint64_t atto_vm_c_predictor_flushes(const OresVmCHost* h) { return h ? h->host.predictor_flushes() : 0; }

OresVmCVm* ores_vm_c_open(OresVmCHost* h, const char* tenant_id, const OresVmGuestModule* module,
                          uint32_t turn_deadline_ms, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!h || !tenant_id || !module) return nullptr;
    try {
        return open_vm(h, tenant_id, only_module(module), only_deadline(turn_deadline_ms), status);
    } catch (...) {
        report(status, Status::HostClosed);
        return nullptr;
    }
}

OresVmCGuest* ores_vm_c_guest_load(const char* path, const char* sha256) {
    if (!path || !sha256) return nullptr;
    try {
        LoadedGuest guest = load_guest_library(path, sha256);
        if (!guest.module) return nullptr;
        return new OresVmCGuest{std::move(guest)};
    } catch (...) {
        return nullptr;
    }
}
void ores_vm_c_guest_free(OresVmCGuest* g) { delete g; }

OresVmCVm* ores_vm_c_open_guest(OresVmCHost* h, const char* tenant_id, const OresVmCGuest* g,
                                uint32_t turn_deadline_ms, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!h || !tenant_id || !g) return nullptr;
    try {
        return open_vm(h, tenant_id, g->guest, only_deadline(turn_deadline_ms), status);
    } catch (...) {
        report(status, Status::HostClosed);
        return nullptr;
    }
}
void ores_vm_c_vm_free(OresVmCVm* v) { delete v; }

OresVmCActor* ores_vm_c_spawn(OresVmCHost* h, OresVmCVm* v, uint32_t kind, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!h || !v) return nullptr;
    return spawn(kind, status, [&] { return h->host.spawn_actor(v->handle, kind); });
}
void ores_vm_c_actor_free(OresVmCActor* a) { delete a; }

int32_t ores_vm_c_call(OresVmCHost* h, OresVmCActor* a, const uint8_t* input, uint32_t input_length,
                       uint8_t* output, uint32_t output_capacity, uint32_t* output_length) {
    if (output_length) *output_length = 0;
    if (!h || !a || !output_length || (!input && input_length) || (!output && output_capacity))
        return ORES_VM_C_INVALID_ARGUMENT;
    try {
        std::vector<std::uint8_t> payload;
        if (input_length) payload.assign(input, input + input_length);
        const TurnResult result = h->host.call(a->actor, std::move(payload)).get();
        if (result.status != Status::Ok) return code(result.status);
        *output_length = static_cast<uint32_t>(result.payload.size());
        if (result.payload.size() > output_capacity) return ORES_VM_C_REPLY_TOO_LARGE;
        if (!result.payload.empty()) std::memcpy(output, result.payload.data(), result.payload.size());
        return ORES_VM_C_OK;
    } catch (...) {
        return ORES_VM_C_BUSY;
    }
}

int32_t ores_vm_c_stop_actor(OresVmCHost* h, OresVmCActor* a) {
    if (!h || !a) return ORES_VM_C_INVALID_ARGUMENT;
    try { return code(h->host.stop_actor(a->actor)); } catch (...) { return ORES_VM_C_BUSY; }
}
int32_t ores_vm_c_begin_shutdown(OresVmCHost* h, OresVmCVm* v) {
    if (!h || !v) return ORES_VM_C_INVALID_ARGUMENT;
    try { return code(h->host.begin_shutdown(v->handle)); } catch (...) { return ORES_VM_C_BUSY; }
}
int32_t ores_vm_c_kill(OresVmCHost* h, OresVmCVm* v) {
    if (!h || !v) return ORES_VM_C_INVALID_ARGUMENT;
    try { return code(h->host.kill(v->handle)); } catch (...) { return ORES_VM_C_BUSY; }
}
int32_t ores_vm_c_wait_closed(OresVmCHost* h, OresVmCVm* v) {
    if (!h || !v) return -1;
    try { return code(h->host.wait_closed(v->handle).reason); } catch (...) { return -1; }
}
const char* ores_vm_c_status_name(int32_t status) { return to_string(static_cast<Status>(status)); }
const char* ores_vm_c_reason_name(int32_t reason) { return to_string(static_cast<FailReason>(reason)); }

OresVmCQueue* ores_vm_c_queue_new(void) {
    try { return new OresVmCQueue; } catch (...) { return nullptr; }
}
void ores_vm_c_queue_free(OresVmCQueue* q) { delete q; }

int32_t ores_vm_c_start(OresVmCHost* h, OresVmCActor* a, const uint8_t* input, uint32_t input_length,
                        OresVmCQueue* q, uint64_t token) {
    if (!h || !a || !q || (!input && input_length)) return ORES_VM_C_INVALID_ARGUMENT;
    TurnQueue& queue = *q->queue;
    const auto withdraw = [&queue] {
        {
            std::lock_guard<std::mutex> lock(queue.mutex);
            --queue.promised;
        }
        queue.changed.notify_all(); // a closed queue may just have become finished
    };
    try {
        std::vector<std::uint8_t> payload;
        if (input_length) payload.assign(input, input + input_length);
        std::unique_ptr<TurnListener> listener = std::make_unique<QueueListener>(q->queue, token);
        {
            std::lock_guard<std::mutex> lock(queue.mutex);
            if (queue.closed) return ORES_VM_C_HOST_CLOSED;
            ++queue.promised;
        }
        try {
            const Status status = h->host.start(a->actor, std::move(payload), listener);
            if (status != Status::Ok) withdraw();
            return code(status);
        } catch (...) {
            withdraw();
            throw;
        }
    } catch (...) {
        return ORES_VM_C_BUSY;
    }
}

uint32_t ores_vm_c_queue_take(OresVmCQueue* q, OresVmCTurnEnd* ends, uint32_t capacity) {
    if (!q || !ends || capacity == 0) return 0;
    TurnQueue& queue = *q->queue;
    std::list<std::unique_ptr<TurnEnd>> taken;
    bool finished;
    {
        std::unique_lock<std::mutex> lock(queue.mutex);
        queue.changed.wait(lock, [&queue] { return !queue.ends.empty() || queue.finished(); });
        auto last = queue.ends.begin();
        for (std::uint32_t i = 0; i < capacity && last != queue.ends.end(); ++i) ++last;
        taken.splice(taken.end(), queue.ends, queue.ends.begin(), last);
        finished = queue.finished();
    }
    if (finished) queue.changed.notify_all(); // the other threads that wait
    std::uint32_t count = 0;
    for (auto& end : taken) {
        OresVmCTurnEnd& out = ends[count++];
        out.token = end->token;
        out.reply = end->result.payload.empty() ? nullptr : end->result.payload.data();
        out.reply_length = static_cast<uint32_t>(end->result.payload.size());
        out.status = code(end->result.status);
        out.owner = end.release();
    }
    return count;
}
void ores_vm_c_turn_end_free(const OresVmCTurnEnd* end) {
    if (end) delete static_cast<TurnEnd*>(end->owner);
}

void ores_vm_c_queue_close(OresVmCQueue* q) {
    if (!q) return;
    {
        std::lock_guard<std::mutex> lock(q->queue->mutex);
        q->queue->closed = true;
    }
    q->queue->changed.notify_all();
}

void ores_vm_c_default_limits(OresVmCLimits* out) {
    if (!out) return;
    const VmLimits defaults;
    each_limit(*out, defaults, [](auto& to, const auto& from) { to = from; });
}
OresVmCVm* ores_vm_c_open_limited(OresVmCHost* h, const char* tenant_id, const OresVmGuestModule* module,
                                  const OresVmCLimits* limits, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!h || !tenant_id || !module || !limits) return nullptr;
    try {
        return open_vm(h, tenant_id, only_module(module), from_c(*limits), status);
    } catch (...) {
        report(status, Status::HostClosed);
        return nullptr;
    }
}
OresVmCVm* ores_vm_c_open_guest_limited(OresVmCHost* h, const char* tenant_id, const OresVmCGuest* g,
                                        const OresVmCLimits* limits, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!h || !tenant_id || !g || !limits) return nullptr;
    try {
        return open_vm(h, tenant_id, g->guest, from_c(*limits), status);
    } catch (...) {
        report(status, Status::HostClosed);
        return nullptr;
    }
}

void atto_vm_c_default_open_options(AttoVmCOpenOptions* out) {
    if (!out) return;
    *out = {};
    ores_vm_c_default_limits(&out->limits);
}
OresVmCVm* atto_vm_c_open_with(OresVmCHost* h, const char* tenant_id, const OresVmGuestModule* module,
                               const AttoVmCOpenOptions* options, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!h || !tenant_id || !module || !options) return nullptr;
    const auto limits = from_c(*options);
    if (!limits) return nullptr;
    try {
        return open_vm(h, tenant_id, only_module(module), *limits, status);
    } catch (...) {
        report(status, Status::HostClosed);
        return nullptr;
    }
}
OresVmCVm* atto_vm_c_open_guest_with(OresVmCHost* h, const char* tenant_id, const OresVmCGuest* g,
                                     const AttoVmCOpenOptions* options, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!h || !tenant_id || !g || !options) return nullptr;
    const auto limits = from_c(*options);
    if (!limits) return nullptr;
    try {
        return open_vm(h, tenant_id, g->guest, *limits, status);
    } catch (...) {
        report(status, Status::HostClosed);
        return nullptr;
    }
}

int32_t ores_vm_c_usage(OresVmCHost* h, OresVmCVm* v, OresVmCUsage* out) {
    if (!h || !v || !out) return ORES_VM_C_INVALID_ARGUMENT;
    *out = {};
    const auto totals = [out](const auto& from) {
        out->turns = from.turns;
        out->turn_ns = from.cpu_ns;
        out->actor_restarts = from.actor_restarts;
        out->actors_terminated = from.actors_terminated;
        out->mail_lost = from.mail_lost;
        out->mail_abandoned = from.mail_abandoned;
    };
    try {
        const VmSnapshot now = h->host.snapshot(v->handle);
        if (now.status == Status::StaleHandle) { // it has ended, or is about to have
            const VmTerminal last = h->host.wait_closed(v->handle);
            totals(last);
            return ORES_VM_C_OK;
        }
        if (now.status != Status::Ok) return code(now.status);
        totals(now);
        out->committed_bytes = now.committed_bytes;
        out->used_bytes = now.used_bytes;
        out->live_actors = now.live_actors;
        out->waiting_messages = now.inflight;
        return ORES_VM_C_OK;
    } catch (...) {
        return ORES_VM_C_BUSY;
    }
}

int32_t ores_vm_c_types_read(const char* actors_json, uint64_t actors_json_length, const char* sha256, OresVmCTypes** types,
                             char* output, uint64_t capacity, uint64_t* length) {
    if (types) *types = nullptr;
    return give(output, capacity, length, [&] {
        if (!types || !sha256 || (!actors_json && actors_json_length)) throw ValueRefused("an argument is NULL");
        // The digest was checked when the library was loaded, so this only tells an old file from a new one.
        *types = new OresVmCTypes{std::make_shared<ActorTypes>(text(actors_json, actors_json_length), sha256)};
        return std::string();
    });
}
void ores_vm_c_types_free(OresVmCTypes* t) { delete t; }

int32_t ores_vm_c_to_frame(const OresVmCTypes* t, uint32_t kind, const char* type, const char* json, uint64_t json_length,
                           uint8_t* output, uint64_t capacity, uint64_t* length) {
    return give(output, capacity, length, [&] {
        if (!t || (!json && json_length)) throw ValueRefused("an argument is NULL");
        return t->types->to_frame(kind, type ? type : "", text(json, json_length));
    });
}

int32_t ores_vm_c_from_frame(const OresVmCTypes* t, uint32_t kind, const uint8_t* frame, uint64_t frame_length, char* output,
                             uint64_t capacity, uint64_t* length) {
    return give(output, capacity, length, [&] {
        if (!t || (!frame && frame_length)) throw ValueRefused("an argument is NULL");
        return t->types->from_frame(kind, frame, frame_length);
    });
}


OresVmCServices* ores_vm_c_services_new(void) {
    try { return new OresVmCServices; } catch (...) { return nullptr; }
}
void ores_vm_c_services_free(OresVmCServices* s) { delete s; }
void ores_vm_c_services_close(OresVmCServices* s) { if (s) s->queue.close(); }

OresVmCActor* ores_vm_c_spawn_service(OresVmCHost* h, OresVmCVm* v, uint32_t kind, OresVmCServices* s, uint64_t token, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!h || !v || !s) return nullptr;
    return spawn(kind, status, [&] { return h->host.spawn_service(v->handle, kind, s->queue, token); });
}

int32_t ores_vm_c_services_take(OresVmCServices* s, OresVmCServiceMail* out) {
    if (!s || !out) return 0;
    *out = {};
    std::unique_ptr<TakenMail> taken;
    while (!taken) { // the message stays where it is until there is memory for it
        try { taken = std::make_unique<TakenMail>(); } catch (...) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    }
    if (!s->queue.take(taken->mail)) return 0;
    taken->sender = {taken->mail.sender, taken->mail.sender_kind};
    out->token = taken->mail.token;
    out->sender = &taken->sender;
    out->sender_kind = taken->mail.sender_kind;
    out->payload = taken->mail.payload.empty() ? nullptr : taken->mail.payload.data();
    out->payload_length = static_cast<uint32_t>(taken->mail.payload.size());
    out->owner = taken.release();
    return 1;
}
int32_t ores_vm_c_service_answer(const OresVmCServiceMail* mail, const uint8_t* answer, uint32_t answer_length) {
    if (!mail || !mail->owner || (!answer && answer_length)) return ORES_VM_C_INVALID_ARGUMENT;
    try {
        std::vector<std::uint8_t> payload;
        if (answer_length) payload.assign(answer, answer + answer_length);
        return code(static_cast<TakenMail*>(mail->owner)->mail.answer(std::move(payload)));
    } catch (...) {
        return ORES_VM_C_BUSY;
    }
}
void ores_vm_c_service_mail_free(const OresVmCServiceMail* mail) {
    if (mail) delete static_cast<TakenMail*>(mail->owner);
}

int32_t ores_vm_c_tell(OresVmCHost* h, OresVmCActor* a, const uint8_t* input, uint32_t input_length) {
    if (!h || !a || (!input && input_length)) return ORES_VM_C_INVALID_ARGUMENT;
    try {
        std::vector<std::uint8_t> payload;
        if (input_length) payload.assign(input, input + input_length);
        std::unique_ptr<TurnListener> nobody;
        return code(h->host.start(a->actor, std::move(payload), nobody));
    } catch (...) {
        return ORES_VM_C_BUSY;
    }
}

int32_t ores_vm_c_to_frame_with(const OresVmCTypes* t, uint32_t kind, const char* type, const char* json, uint64_t json_length,
                                OresVmCActor* const* actors, uint32_t actor_count, uint8_t* output, uint64_t capacity, uint64_t* length) {
    return give(output, capacity, length, [&] {
        if (!t || (!json && json_length) || (!actors && actor_count)) throw ValueRefused("an argument is NULL");
        std::vector<ActorTypes::Target> targets;
        for (std::uint32_t i = 0; i < actor_count; ++i) {
            if (!actors[i]) throw ValueRefused("an actor is NULL");
            targets.push_back({actors[i]->actor.guest_ref(), actors[i]->kind});
        }
        return t->types->to_frame(kind, type ? type : "", text(json, json_length), targets);
    });
}
int32_t ores_vm_c_message_from_frame(const OresVmCTypes* t, uint32_t kind, const uint8_t* frame, uint64_t frame_length,
                                     char* output, uint64_t capacity, uint64_t* length) {
    return give(output, capacity, length, [&] {
        if (!t || (!frame && frame_length)) throw ValueRefused("an argument is NULL");
        return t->types->message_from_frame(kind, frame, static_cast<std::size_t>(frame_length));
    });
}

int32_t ores_vm_c_wait_idle(OresVmCHost* h, OresVmCVm* v, uint32_t timeout_ms) {
    if (!h || !v) return ORES_VM_C_INVALID_ARGUMENT;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const VmSnapshot now = h->host.snapshot(v->handle);
        if (now.status == Status::StaleHandle) return ORES_VM_C_OK;
        if (now.status != Status::Ok) return code(now.status);
        if (now.inflight == 0 && now.running == 0) return ORES_VM_C_OK;
        if (std::chrono::steady_clock::now() >= end) return ORES_VM_C_BUSY;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

} // extern "C"
namespace {
std::string text(const char* s) { return s ? s : ""; }
void say(char* why, std::uint32_t capacity, const char* reason) {
    if (!why || !capacity) return;
    const std::size_t length = std::min<std::size_t>(std::strlen(reason), capacity - 1);
    std::memcpy(why, reason, length);
    why[length] = '\0';
}
} // namespace
extern "C" {
OresVmCFiles* ores_vm_c_files_new(OresVmCHost* h, uint32_t threads) {
    if (!h) return nullptr;
    try { return new OresVmCFiles{{h->host, threads}}; } catch (...) { return nullptr; }
}
void ores_vm_c_files_free(OresVmCFiles* f) { delete f; }

OresVmCActor* ores_vm_c_files_open(OresVmCFiles* f, OresVmCVm* v, uint32_t kind, const OresVmCTypes* t, const OresVmCFileGrant* from,
                                   int32_t* status, char* why, uint32_t why_capacity) {
    say(why, why_capacity, "");
    report(status, Status::InvalidArgument);
    if (!f || !v || !t || !from || !from->root) return nullptr;
    OresVmCActor* out = nullptr;
    try {
        FileGrant grant;
        grant.root = from->root;
        grant.max_written_bytes = from->max_written_bytes;
        for (std::size_t i = 0; i < grant.ceilings.size(); ++i) {
            const OresVmCFileScopes& scopes = from->ceilings[i];
            grant.ceilings[i] = {text(scopes.allow_read), text(scopes.allow_write), text(scopes.deny_read), text(scopes.deny_write)};
        }
        out = spawn(kind, status, [&] { return f->files.open(v->handle, kind, t->types, grant); });
    } catch (const std::exception& refused) {
        say(why, why_capacity, refused.what());
    }
    return out;
}

int32_t ores_vm_c_http_has_tls(void) { return TenantHttp::has_tls(); }
OresVmCHttp* ores_vm_c_http_new(OresVmCHost* h, uint32_t lookups, const char* ca_file, char* why, uint32_t why_capacity) {
    say(why, why_capacity, "");
    if (!h) return nullptr;
    try {
        return new OresVmCHttp{{h->host, lookups, text(ca_file)}};
    } catch (const std::exception& refused) {
        say(why, why_capacity, refused.what());
        return nullptr;
    }
}
void ores_vm_c_http_free(OresVmCHttp* h) { delete h; }

OresVmCActor* ores_vm_c_http_open(OresVmCHttp* h, OresVmCVm* v, uint32_t kind, const OresVmCTypes* t, const OresVmCHttpGrant* from,
                                  int32_t* status, char* why, uint32_t why_capacity) {
    say(why, why_capacity, "");
    report(status, Status::InvalidArgument);
    if (!h || !v || !t || !from) return nullptr;
    OresVmCActor* out = nullptr;
    try {
        HttpGrant grant;
        for (std::size_t i = 0; i < grant.ceilings.size(); ++i) grant.ceilings[i] = {text(from->ceilings[i].allow), text(from->ceilings[i].deny)};
        if (from->max_open) grant.max_open = from->max_open;
        if (from->timeout_ms) grant.timeout_ms = from->timeout_ms;
        if (from->max_body_bytes) grant.max_body_bytes = static_cast<std::size_t>(from->max_body_bytes);
        out = spawn(kind, status, [&] { return h->http.open(v->handle, kind, t->types, grant); });
    } catch (const std::exception& refused) {
        say(why, why_capacity, refused.what());
    }
    return out;
}
int32_t atto_vm_c_upgrade(OresVmCHost* h, OresVmCVm* v, const OresVmCGuest* next, uint32_t patience_ms, AttoVmCUpgrade* result) {
    if (result) *result = {};
    if (!h || !v || !next) return ORES_VM_C_INVALID_ARGUMENT;
    try {
        const LoadedGuest& guest = next->guest;
        const VmUpgradeResult done = h->host.upgrade(v->handle, {guest.module, guest.owner, guest.contract}, std::chrono::milliseconds(patience_ms));
        if (result) *result = {done.code_generation, done.switched, done.left, done.kind, 0};
        return code(done.status);
    } catch (...) {
        return ORES_VM_C_BUSY;
    }
}

AttoVmCDeploy* atto_vm_c_deploy_new(OresVmCHost* h, const AttoVmCDeployOptions* from, int32_t* status, char* why, uint32_t why_capacity) {
    say(why, why_capacity, "");
    report(status, Status::InvalidArgument);
    if (!h || !from) return nullptr;
    try {
        std::unique_ptr<AttoVmCDeploy> out(new AttoVmCDeploy{TenantDeploy(h->host)});
        std::string reason;
        const Status got = out->deploy.listen({text(from->socket), text(from->service), text(from->store), text(from->build)}, reason);
        report(status, got);
        say(why, why_capacity, reason.c_str());
        return got == Status::Ok ? out.release() : nullptr;
    } catch (...) {
        report(status, Status::Busy);
        return nullptr;
    }
}
void atto_vm_c_deploy_free(AttoVmCDeploy* d) { delete d; }

int32_t atto_vm_c_deploy_offer(AttoVmCDeploy* d, const char* name, const OresVmCGuest* built_in, char* why, uint32_t why_capacity) {
    say(why, why_capacity, "");
    if (!d || !name || !built_in) return ORES_VM_C_INVALID_ARGUMENT;
    try {
        std::string reason;
        const Status got = d->deploy.offer(name, built_in->guest, reason);
        say(why, why_capacity, reason.c_str());
        return code(got);
    } catch (...) {
        return ORES_VM_C_BUSY;
    }
}

namespace {
OresVmCVm* deploy_open(AttoVmCDeploy* d, const char* name, const char* tenant_id, const VmLimits& limits, int32_t* status) {
    try {
        auto out = std::make_unique<OresVmCVm>();
        VmSpec spec;
        spec.tenant_id = tenant_id;
        spec.limits = limits;
        VmOpenResult result = d->deploy.open(name, std::move(spec));
        report(status, result.status);
        if (result.status != Status::Ok) return nullptr;
        out->handle = std::move(result.handle);
        return out.release();
    } catch (...) {
        report(status, Status::HostClosed);
        return nullptr;
    }
}
} // namespace
OresVmCVm* atto_vm_c_deploy_open(AttoVmCDeploy* d, const char* name, const char* tenant_id, const OresVmCLimits* limits, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!d || !name || !tenant_id || !limits) return nullptr;
    return deploy_open(d, name, tenant_id, from_c(*limits), status);
}
OresVmCVm* atto_vm_c_deploy_open_with(AttoVmCDeploy* d, const char* name, const char* tenant_id, const AttoVmCOpenOptions* options, int32_t* status) {
    report(status, Status::InvalidArgument);
    if (!d || !name || !tenant_id || !options) return nullptr;
    const auto limits = from_c(*options);
    return limits ? deploy_open(d, name, tenant_id, *limits, status) : nullptr;
}

int32_t atto_vm_c_deploy_poll(AttoVmCDeploy* d, uint32_t timeout_ms) {
    if (!d) return -1;
    try {
        return d->deploy.poll(static_cast<int>(std::min<std::uint32_t>(timeout_ms, INT32_MAX)));
    } catch (...) { // out of memory. The next call goes on.
        return 0;
    }
}
int32_t atto_vm_c_deploy_started(AttoVmCDeploy* d) { return d && d->deploy.started() ? ORES_VM_C_OK : ORES_VM_C_INVALID_ARGUMENT; }
} // extern "C"
