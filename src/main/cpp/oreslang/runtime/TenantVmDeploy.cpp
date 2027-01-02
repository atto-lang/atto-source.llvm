#include "oreslang/runtime/TenantVmDeploy.hpp"
#include "oreslang/runtime/AttoCanaryDecideV1.h"
#include "oreslang/runtime/AttoDeployControlV1.h"
#include "oreslang/runtime/AttoDeployStoreV1.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <list>
#include <mutex>
#include <utility>
#include <vector>

namespace oreslang::runtime::vm {

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

struct Version {
    LoadedGuest guest;
    std::uint64_t id = 0;
    std::uint64_t salt = 0; // from its digest
    GuestVersion code() const { return {guest.module, guest.owner, guest.contract}; }
};
using VersionRef = std::shared_ptr<const Version>;

VersionRef version_of(LoadedGuest guest, std::uint64_t salt = 0) {
    static std::atomic<std::uint64_t> last{0};
    auto version = std::make_shared<Version>();
    version->guest = std::move(guest);
    version->id = ++last;
    version->salt = salt;
    return version;
}

struct Counts {
    std::uint64_t good = 0;
    std::uint64_t bad = 0;
};

// Of its fields, only the polling thread touches those after `key`.
struct Member {
    VmHandle vm;
    std::uint64_t key = 0;
    VersionRef on;
    Counts from;             // its totals when it got this code
    std::uint64_t step = 0;  // its good turns when the canary's step began
    std::uint32_t tries = 0; // to switch it, without success
    Clock::time_point next_try;
    Status refused = Status::Ok; // why it did not switch, other than that it was busy
};

struct Seen {
    bool gone = false;
    bool running = false; // neither ended nor shutting down
    Counts now;
};

// One program, and the tenants that run it. Requests and ticks come from the polling thread, and other threads open tenants.
class Program {
public:
    Program(TenantVmHost& host, std::string name, VersionRef built_in) : name(std::move(name)), host_(host), stable_(std::move(built_in)) {}
    const std::string name;

    bool prepare() { return atto_deploy_receipts_open_v1(&receipts_) == ATTO_DEPLOY_OK; }

    // Before any tenant is open.
    bool begin_with(const AttoActorImageV1* image, std::string& why) {
        const VersionRef version = find(image);
        if (!version || !fits(*stable_, *version, why)) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        stable_ = version;
        return true;
    }

    VmOpenResult open(VmSpec spec) {
        std::list<Member> one(1);
        Member& member = one.front();
        member.key = atto_deploy_text_key_v1(spec.tenant_id.data(), spec.tenant_id.size());
        {
            std::lock_guard<std::mutex> lock(mutex_);
            member.on = wanted_locked(member);
        }
        spec.module = member.on->guest.module;
        spec.module_owner = member.on->guest.owner;
        spec.contract = member.on->guest.contract;
        VmOpenResult result = host_.open(std::move(spec));
        if (result.status != Status::Ok) return result;
        member.vm = result.handle;
        std::lock_guard<std::mutex> lock(mutex_);
        members_.splice(members_.end(), one); // cannot fail. If the traffic has changed meanwhile, settle() switches it.
        return result;
    }

    // Takes late tenants to the code they should run. True if there are some left.
    bool settle(milliseconds budget) {
        const auto deadline = Clock::now() + budget;
        bool late = false;
        for (Member* member : present()) {
            const VersionRef to = wanted(*member);
            if (member->on == to) continue;
            if (Clock::now() >= deadline || Clock::now() < member->next_try) {
                late = late || look(*member).running;
                continue;
            }
            late = !move(*member, to) || late;
        }
        return late;
    }

    void forget_ended() {
        for (Member* member : present()) (void)note(*member);
    }

    bool canary_runs() const { return canary_.phase == ATTO_CANARY_RUNNING || canary_.phase == ATTO_CANARY_ROLLING_BACK; }

    static const AttoDeployTargetV1 operations;

private:
    // The canary is this state machine. IDLE -> RUNNING -> PROMOTED, or -> ROLLING_BACK -> ROLLED_BACK. In ROLLING_BACK no
    // tenant is wanted on the candidate any more, and it ends when none is there, other than those that cannot go back.
    struct Canary {
        AttoCanaryPhaseV1 phase = ATTO_CANARY_IDLE;
        AttoCanaryPolicyV1 policy{};
        std::uint32_t step = 0;
        std::uint64_t step_began = 0;
        bool waiting = false;
        bool released = false;
        std::uint64_t samples = 0;  // of this step
        std::uint64_t failures = 0; // of all steps
        Counts ended;               // by tenants that have ended, in the step and in all
    };

    TenantVmHost& host_;
    mutable std::mutex mutex_; // members_ itself, stable_, candidate_ and share_. Never held while a tenant switches.
    std::list<Member> members_;
    VersionRef stable_, candidate_;
    std::uint32_t share_ = 0; // of 10000
    std::uint64_t epoch_ = 1;
    std::vector<VersionRef> loaded_; // through the endpoint
    Canary canary_;
    AttoDeployReceiptsV1 receipts_{};
    std::string reason_;

    static Program& self(void* target) { return *static_cast<Program*>(target); }
    static AttoActorImageV1* handle(const VersionRef& version) {
        return reinterpret_cast<AttoActorImageV1*>(const_cast<Version*>(version.get()));
    }
    VersionRef find(const AttoActorImageV1* image) const {
        for (const VersionRef& version : loaded_)
            if (handle(version) == image) return version;
        return nullptr;
    }
    AttoDeployStatusV1 refuse(AttoDeployStatusV1 status, std::string why) {
        reason_ = std::move(why);
        std::replace_if(reason_.begin(), reason_.end(), [](char c) { return static_cast<unsigned char>(c) < ' '; }, ' ');
        return status;
    }

    // ---- who runs what

    bool chosen_locked(const Member& member) const {
        return candidate_ && atto_deploy_bucket_v1(candidate_->salt, member.key) < share_;
    }
    const VersionRef& wanted_locked(const Member& member) const { return chosen_locked(member) ? candidate_ : stable_; }
    VersionRef wanted(const Member& member) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return wanted_locked(member);
    }
    // Others only add to the list, so these stay valid until this thread removes one.
    std::vector<Member*> present() {
        std::vector<Member*> out;
        std::lock_guard<std::mutex> lock(mutex_);
        out.reserve(members_.size());
        for (Member& member : members_) out.push_back(&member);
        return out;
    }
    void remove(const Member& gone) {
        std::list<Member> out; // let go of without the lock
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto at = members_.begin(); at != members_.end(); ++at)
            if (&*at == &gone) return out.splice(out.begin(), members_, at);
    }

    Seen look(const Member& member) const {
        Seen out;
        const VmSnapshot now = host_.snapshot(member.vm);
        if (now.status == Status::Ok) {
            out.running = now.phase == Phase::Running;
            out.now = {now.good_turns, now.actor_restarts + now.actors_terminated};
            return out;
        }
        const VmTerminal last = host_.wait_closed(member.vm); // it is gone already, or will be in a moment
        const bool failed = last.phase == Phase::Failed && last.reason != FailReason::HostKill && last.reason != FailReason::HostClosed;
        out.gone = true;
        out.now = {last.good_turns, last.actor_restarts + last.actors_terminated + failed};
        return out;
    }
    // As look(), and a tenant that has ended leaves the list. What it did for the canary stays.
    Seen note(Member& member) {
        const Seen seen = look(member);
        if (!seen.gone) return seen;
        if (canary_.phase == ATTO_CANARY_RUNNING && member.on == candidate_) {
            canary_.ended.good += seen.now.good - member.step;
            canary_.ended.bad += seen.now.bad - member.from.bad;
        }
        remove(member);
        return seen;
    }

    // False if it is late. A short wait at first, and a longer one each time, as its other turns wait meanwhile.
    bool move(Member& member, const VersionRef& to) {
        constexpr std::uint32_t most = 11;
        const milliseconds patience(std::int64_t{1} << std::min(member.tries, most));
        const VmUpgradeResult done = host_.upgrade(member.vm, to->code(), patience);
        if (done.status == Status::Ok) {
            member.on = to;
            member.from = {done.good_turns, done.failures};
            member.step = done.good_turns;
            member.tries = 0;
            member.next_try = {};
            member.refused = Status::Ok;
            return true;
        }
        if (!look(member).running) return true; // it ends on the code it has
        const bool busy = done.status == Status::Busy;
        member.refused = busy ? Status::Ok : done.status;
        member.next_try = Clock::now() + (busy ? std::max(2 * patience, milliseconds(20)) : milliseconds(1000));
        ++member.tries;
        return false;
    }
    // How many running tenants are still on other code than they should be. Without `stuck`, only those that will switch once
    // a turn has ended. One without the memory for it may never do so. It keeps its code, which stays loaded for it.
    std::size_t late(bool stuck) {
        std::size_t out = 0;
        for (Member* member : present())
            out += member->on != wanted(*member) && (stuck || member->refused == Status::Ok) && look(*member).running;
        return out;
    }
    std::string late_reason(std::size_t count) const {
        return std::to_string(count) + (count == 1 ? " tenant has" : " tenants have") + " not switched yet, because of a turn that runs, a lack of memory, or an actor that the version does not have";
    }

    void route(std::uint32_t share) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            share_ = share;
        }
        ++epoch_;
        for (Member* member : present()) { // what made one late before need not hold now
            member->tries = 0;
            member->next_try = {};
            member->refused = Status::Ok;
        }
    }
    void end_with(VersionRef version) { // a copy, because it is one of the two that change here
        VersionRef old_stable, old_candidate; // let go of without the lock
        {
            std::lock_guard<std::mutex> lock(mutex_);
            old_stable = std::exchange(stable_, std::move(version));
            old_candidate = std::exchange(candidate_, nullptr);
            share_ = 0;
        }
        ++epoch_;
    }

    void count(AttoDeployHealthReportV1& out) {
        out = {};
        for (Member* member : present()) {
            const Seen seen = note(*member);
            if (!seen.running) continue;
            const bool on_candidate = candidate_ && member->on == candidate_;
            const bool unhealthy = seen.now.bad > member->from.bad || member->refused != Status::Ok;
            ++(on_candidate ? out.candidate_members : out.stable_members);
            (on_candidate ? out.candidate_unhealthy : out.stable_unhealthy) += unhealthy;
        }
    }

    // ---- requests

    static bool fits(const Version& from, const Version& to, std::string& why) {
        // Both ways, because going back is an upgrade as well.
        VmUpgradeResult result = check_upgrade(from.code(), to.code());
        if (result.status == Status::Ok) result = check_upgrade(to.code(), from.code());
        const std::string actor = "the actor with the number " + std::to_string(result.kind);
        switch (result.status) {
            case Status::Ok: return true;
            case Status::NoContract: why = "the library does not say what its actors take and keep; build it with a newer lowering tool"; break;
            case Status::StateChanged: why = actor + " keeps its state in another form, and no upgrade or downgrade block leads there"; break;
            default:
                why = actor + " takes or answers something else";
        }
        return false;
    }

    AttoDeployStatusV1 stage(const AttoDeployRequestV1& request) {
        const VersionRef version = find(request.candidate);
        if (!version || version->id != request.candidate_id) return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (request.key_argument)
            return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "tenants are chosen by their name, not by an argument of an actor");
        if (request.drain_policy != ATTO_DEPLOY_DRAIN_DEFAULT)
            return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "a drain policy is not for tenants: their receives are not cancelled");
        if (request.expected_epoch != epoch_) return ATTO_DEPLOY_STALE_EPOCH;
        if (candidate_) return refuse(ATTO_DEPLOY_BUSY, "another version is staged");
        std::string why;
        if (!fits(*stable_, *version, why)) return refuse(ATTO_DEPLOY_INCOMPATIBLE, why);
        canary_ = {};
        std::lock_guard<std::mutex> lock(mutex_);
        candidate_ = version;
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 traffic(const AttoDeployRequestV1& request, AttoDeployRoutingReceiptV1& routing) {
        if (request.candidate_bps > ATTO_DEPLOY_BPS_TOTAL) return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (request.expected_epoch != epoch_) return ATTO_DEPLOY_STALE_EPOCH;
        if (request.candidate_bps && !candidate_) return ATTO_DEPLOY_NO_CANDIDATE;
        AttoDeployHealthReportV1 before, after;
        count(before);
        route(request.candidate_bps);
        (void)settle(milliseconds(200));
        count(after);
        if (after.candidate_members > before.candidate_members) routing.moved_to_candidate = after.candidate_members - before.candidate_members;
        if (after.candidate_members < before.candidate_members) routing.moved_to_stable = before.candidate_members - after.candidate_members;
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 promote() {
        if (!candidate_) return ATTO_DEPLOY_NO_CANDIDATE;
        if (share_ != ATTO_DEPLOY_BPS_TOTAL) return refuse(ATTO_DEPLOY_BUSY, "the version does not have all traffic");
        if (const std::size_t count = late(true)) return refuse(ATTO_DEPLOY_BUSY, late_reason(count));
        end_with(candidate_);
        return ATTO_DEPLOY_OK;
    }
    AttoDeployStatusV1 abort() {
        if (!candidate_) return ATTO_DEPLOY_NO_CANDIDATE;
        if (share_) return refuse(ATTO_DEPLOY_BUSY, "the version has traffic");
        if (const std::size_t count = late(false)) return refuse(ATTO_DEPLOY_BUSY, late_reason(count));
        end_with(stable_);
        return ATTO_DEPLOY_OK;
    }

    static bool valid(const AttoCanaryPolicyV1& policy) {
        constexpr std::uint64_t most_milliseconds = std::uint64_t{366} * 24 * 3600 * 1000;
        if (!policy.step_count || policy.step_count > ATTO_CANARY_MAX_STEPS || policy.healthy || !policy.min_samples ||
            policy.min_samples > INT64_MAX || policy.max_failures > INT64_MAX || !policy.max_ticks || policy.max_ticks > most_milliseconds)
            return false;
        std::uint32_t last = 0;
        for (std::uint32_t i = 0; i < policy.step_count; ++i) {
            if (policy.steps_bps[i] <= last) return false;
            last = policy.steps_bps[i];
        }
        return last == ATTO_DEPLOY_BPS_TOTAL;
    }
    AttoDeployStatusV1 start_canary(const AttoDeployRequestV1& request) {
        if (!valid(request.policy)) return ATTO_DEPLOY_INVALID_ARGUMENT;
        if (canary_runs()) return refuse(ATTO_DEPLOY_BUSY, "a canary runs");
        if (request.expected_epoch != epoch_) return ATTO_DEPLOY_STALE_EPOCH;
        if (!candidate_) return ATTO_DEPLOY_NO_CANDIDATE;
        if (share_) return refuse(ATTO_DEPLOY_BUSY, "the version has traffic");
        if (const std::size_t count = late(false)) return refuse(ATTO_DEPLOY_BUSY, late_reason(count));
        canary_ = {};
        canary_.policy = request.policy;
        canary_.phase = ATTO_CANARY_RUNNING;
        begin_step(0, request.now);
        return ATTO_DEPLOY_OK;
    }
    void begin_step(std::uint32_t step, std::uint64_t now) {
        canary_.step = step;
        canary_.step_began = now;
        canary_.waiting = canary_.released = false;
        canary_.samples = canary_.ended.good = 0;
        for (Member* member : present())
            if (member->on == candidate_) member->step = look(*member).now.good;
        route(canary_.policy.steps_bps[step]);
        (void)settle(milliseconds(200));
    }
    void roll_back() {
        canary_.phase = ATTO_CANARY_ROLLING_BACK;
        canary_.waiting = false;
        route(0);
    }
    void tick(std::uint64_t now) {
        (void)settle(milliseconds(200));
        if (canary_.phase == ATTO_CANARY_RUNNING) step_forward(now);
        if (canary_.phase != ATTO_CANARY_ROLLING_BACK) return;
        (void)settle(milliseconds(200));
        if (!late(false)) {
            end_with(stable_);
            canary_.phase = ATTO_CANARY_ROLLED_BACK;
        }
    }
    void step_forward(std::uint64_t now) {
        std::int64_t members = 0;
        std::uint64_t samples = 0, failures = 0;
        bool all_there = true;
        for (Member* member : present()) {
            const bool there = member->on == candidate_, chosen = wanted(*member) == candidate_;
            const Seen seen = note(*member); // may remove it
            if (seen.gone) continue;
            if (there) {
                samples += seen.now.good - member->step;
                failures += seen.now.bad - member->from.bad;
            }
            if (!seen.running || !chosen) continue;
            ++members;
            if (there) continue;
            all_there = false;
            failures += member->refused != Status::Ok; // it cannot take the version
        }
        canary_.samples = samples + canary_.ended.good;
        canary_.failures = failures + canary_.ended.bad;
        const auto number = [](std::uint64_t value) { return static_cast<std::int64_t>(std::min<std::uint64_t>(value, INT64_MAX)); };
        const AttoCanaryPolicyV1& policy = canary_.policy;
        const std::int64_t elapsed = now > canary_.step_began ? number(now - canary_.step_began) : 0, most = number(policy.max_ticks);
        AttoCanaryActionV1 action = atto_canary_decide_v1(members, number(canary_.failures), number(policy.max_failures), number(canary_.samples),
                                                          number(policy.min_samples), elapsed, most);
        // A tenant that is late has not tried the version yet.
        action = atto_canary_held_decide_v1(action, all_there, elapsed, most);
        canary_.waiting = policy.held && !canary_.released && action == ATTO_CANARY_ADVANCE;
        action = atto_canary_held_decide_v1(action, !canary_.waiting, elapsed, most);
        if (action == ATTO_CANARY_ROLLBACK) return roll_back();
        if (action == ATTO_CANARY_HOLD) return;
        if (canary_.step + 1 < policy.step_count) return begin_step(canary_.step + 1, now);
        end_with(candidate_);
        canary_.phase = ATTO_CANARY_PROMOTED;
    }

    AttoDeployStatusV1 run(const AttoDeployRequestV1& request, AttoDeployRoutingReceiptV1& routing) {
        switch (request.kind) {
            case ATTO_DEPLOY_OP_CANARY_START: return start_canary(request);
            case ATTO_DEPLOY_OP_CANARY_CANCEL:
                if (!canary_runs()) return ATTO_DEPLOY_NO_CANDIDATE;
                if (canary_.phase == ATTO_CANARY_RUNNING) roll_back();
                (void)settle(milliseconds(200)); // the next tick ends it
                return ATTO_DEPLOY_OK;
            case ATTO_DEPLOY_OP_CANARY_CONTINUE:
                if (canary_.phase != ATTO_CANARY_RUNNING) return ATTO_DEPLOY_NO_CANDIDATE;
                if (request.expected_epoch != epoch_) return ATTO_DEPLOY_STALE_EPOCH;
                if (!canary_.waiting) return refuse(ATTO_DEPLOY_BUSY, "this step has not passed yet");
                canary_.released = true;
                return ATTO_DEPLOY_OK;
            case ATTO_DEPLOY_OP_COMPARE: return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "the versions of a tenant cannot be compared");
            case ATTO_DEPLOY_OP_RESTORE: return refuse(ATTO_DEPLOY_INVALID_ARGUMENT, "a tenant keeps no state from before an upgrade");
            default: break;
        }
        if (canary_runs()) return refuse(ATTO_DEPLOY_BUSY, "a canary runs");
        if (request.kind == ATTO_DEPLOY_OP_STAGE) return stage(request);
        if (request.kind == ATTO_DEPLOY_OP_SET_TRAFFIC) return traffic(request, routing);
        if (request.expected_epoch != epoch_) return ATTO_DEPLOY_STALE_EPOCH;
        return request.kind == ATTO_DEPLOY_OP_PROMOTE ? promote() : abort();
    }

    // ---- what the endpoint calls. It is C, so nothing may be thrown through it.

    template <class Work> static AttoDeployStatusV1 guarded(Work work) noexcept {
        try {
            return work();
        } catch (const std::exception&) {
            return ATTO_DEPLOY_RESOURCE_LIMIT;
        }
    }
    static AttoDeployStatusV1 load_entry(void* target, const char* path, const std::uint8_t sha256[32], const char*, AttoActorImageV1** image,
                                         std::uint64_t* id) {
        Program& program = self(target);
        return guarded([&] {
            program.reason_.clear();
            char hex[65];
            atto_deploy_hex_v1(sha256, hex);
            LoadedGuest guest = load_guest_library(path, hex);
            if (!guest.module) return program.refuse(ATTO_DEPLOY_INVALID_ARTIFACT, guest.error);
            std::uint64_t salt = 0;
            for (int i = 0; i < 8; ++i) salt = salt << 8 | sha256[i];
            program.loaded_.push_back(version_of(std::move(guest), salt));
            *image = handle(program.loaded_.back());
            *id = program.loaded_.back()->id;
            return ATTO_DEPLOY_OK;
        });
    }
    static AttoDeployStatusV1 retire_entry(void* target, AttoActorImageV1* image) {
        Program& program = self(target);
        for (auto at = program.loaded_.begin(); at != program.loaded_.end(); ++at) {
            if (handle(*at) != image) continue;
            // By a route, by a tenant, or by one of its actors that stayed on old code.
            if (at->use_count() > 1 || (*at)->guest.owner.use_count() > 1) return ATTO_DEPLOY_BUSY;
            program.loaded_.erase(at);
            return ATTO_DEPLOY_OK;
        }
        return ATTO_DEPLOY_INVALID_ARGUMENT;
    }
    static std::uint64_t epoch_entry(void* target) { return self(target).epoch_; }
    static AttoDeployStatusV1 health_entry(void* target, AttoDeployHealthReportV1* out) {
        return guarded([&] {
            self(target).count(*out);
            return ATTO_DEPLOY_OK;
        });
    }
    static AttoDeployStatusV1 tick_entry(void* target, std::uint64_t now, AttoCanaryReportV1* out) {
        Program& program = self(target);
        AttoDeployHealthReportV1 health{};
        const auto status = guarded([&] {
            program.tick(now);
            program.count(health);
            return ATTO_DEPLOY_OK;
        });
        *out = {};
        out->phase = program.canary_.phase;
        out->step = program.canary_.step;
        out->candidate_bps = program.share_;
        out->on_candidate = health.candidate_members;
        out->samples = program.canary_.samples;
        out->failures = program.canary_.failures;
        out->routing_epoch = program.epoch_;
        out->waiting = program.canary_.waiting && !program.canary_.released;
        return status;
    }
    static AttoDeployStatusV1 issue_entry(void* target, AttoDeployOperationIdV1* out) {
        return atto_deploy_receipts_issue_v1(&self(target).receipts_, out);
    }
    static AttoDeployStatusV1 run_entry(void* target, const AttoDeployRequestV1* request, AttoDeployRoutingReceiptV1* routing) {
        Program& program = self(target);
        AttoDeployHealthReportV1 now{};
        const auto status = guarded([&] { return program.run(*request, *routing); });
        (void)health_entry(target, &now);
        routing->routing_epoch = program.epoch_;
        routing->candidate_bps = program.share_;
        routing->members = now.stable_members + now.candidate_members;
        routing->on_candidate = now.candidate_members;
        return status;
    }
    static AttoDeployStatusV1 submit_entry(void* target, AttoDeployOperationIdV1 id, const AttoDeployRequestV1* request,
                                           AttoDeployOperationReceiptV1* out) {
        self(target).reason_.clear();
        return atto_deploy_receipts_submit_v1(&self(target).receipts_, id, request, run_entry, target, out);
    }
    static AttoDeployStatusV1 status_entry(void* target, AttoDeployOperationIdV1 id, AttoDeployOperationReceiptV1* out) {
        self(target).reason_.clear(); // that of an earlier request
        return atto_deploy_receipts_status_v1(&self(target).receipts_, id, out);
    }
    static const char* reason_entry(void* target) { return self(target).reason_.c_str(); }
};

const AttoDeployTargetV1 Program::operations{load_entry,   retire_entry, epoch_entry, health_entry, tick_entry, issue_entry,
                                             submit_entry, status_entry, nullptr,     reason_entry, "tenant",   nullptr, nullptr, nullptr, nullptr};

} // namespace

struct TenantDeploy::Impl {
    explicit Impl(TenantVmHost& vm_host) : host(vm_host) {}
    TenantVmHost& host;
    // One thread at a time at the endpoint. A poll lets go of it again and again, but takes it back at once. So whoever
    // wants it holds `next` while it waits, and then the poll comes after it.
    std::mutex next, polling;
    std::unique_lock<std::mutex> endpoint() {
        std::lock_guard<std::mutex> turn(next);
        return std::unique_lock<std::mutex>(polling);
    }
    AttoDeployControlV1* control = nullptr;
    bool store = false;
    std::mutex mutex; // the list itself
    std::vector<std::unique_ptr<Program>> programs;
    Clock::time_point next_look;

    Program* find(const std::string& name) {
        std::lock_guard<std::mutex> lock(mutex);
        for (const auto& program : programs)
            if (program->name == name) return program.get();
        return nullptr;
    }
};

TenantDeploy::TenantDeploy(TenantVmHost& host) : impl_(std::make_unique<Impl>(host)) {}
TenantDeploy::~TenantDeploy() {
    if (impl_->control) (void)atto_deploy_control_close_v1(impl_->control);
}

Status TenantDeploy::listen(const DeployOptions& options, std::string& why) {
    const auto polling = impl_->endpoint();
    why.clear();
    if (impl_->control || options.socket.empty() == options.service.empty()) {
        why = "give a socket or a service, and once";
        return Status::InvalidArgument;
    }
    AttoDeployControlV1* control = nullptr;
    const AttoDeployStatusV1 opened = options.service.empty() ? atto_deploy_control_open_v1(options.socket.c_str(), &control)
                                                              : atto_deploy_control_open_service_v1(options.service.c_str(), &control);
    if (opened != ATTO_DEPLOY_OK) {
        why = opened == ATTO_DEPLOY_BUSY ? "another process uses this socket, or holds the service's directory"
              : options.service.empty()  ? "the socket needs an absolute path in a directory that only this user can enter"
                                         : "the service needs a name of up to 48 characters (a-z, 0-9, '.', '_', '-'), and $ATTO_DEPLOY_DIR "
                                           "or /tmp/atto-deploy-UID must be a directory that only this user can enter";
        return opened == ATTO_DEPLOY_BUSY ? Status::Busy : Status::InvalidArgument;
    }
    if (!options.store.empty()) {
        const AttoDeployStatusV1 used = atto_deploy_control_use_store_v1(control, options.store.c_str(), options.build.c_str());
        if (used != ATTO_DEPLOY_OK) {
            (void)atto_deploy_control_close_v1(control);
            why = used == ATTO_DEPLOY_BUSY ? "another process uses the store"
                                           : "the store needs an absolute directory that only this user can enter, and the name of this build";
            return used == ATTO_DEPLOY_BUSY ? Status::Busy : Status::InvalidArgument;
        }
        impl_->store = true;
    }
    impl_->control = control;
    return Status::Ok;
}

Status TenantDeploy::offer(const std::string& name, LoadedGuest built_in, std::string& why) {
    const auto polling = impl_->endpoint();
    why.clear();
    if (!impl_->control || !built_in.module || impl_->find(name)) {
        why = impl_->control ? "the program has no library, or its name is taken" : "listen first";
        return Status::InvalidArgument;
    }
    const GuestVersion code{built_in.module, built_in.owner, built_in.contract};
    if (const VmUpgradeResult self = check_upgrade(code, code); self.status != Status::Ok) {
        why = "the library does not say what its actors take and keep; build it with a newer lowering tool";
        return self.status;
    }
    const char* const limits = "64 programs at most, with names of up to 63 letters, digits, '.', '_' and '-'";
    auto program = std::make_unique<Program>(impl_->host, name, version_of(std::move(built_in)));
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->programs.size() == ATTO_DEPLOY_CONTROL_MAX_COHORTS) {
            why = limits;
            return Status::InvalidArgument;
        }
    }
    if (!program->prepare()) {
        why = "the system gave no random number";
        return Status::Busy;
    }
    Program* const target = program.get();
    {
        // First, because the endpoint keeps the pointer from here on.
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->programs.push_back(std::move(program));
    }
    std::string stored;
    if (impl_->store) {
        AttoActorImageV1* image = nullptr;
        const AttoDeployStatusV1 got =
            atto_deploy_control_restore_target_v1(impl_->control, name.c_str(), name.c_str(), &Program::operations, target, &image);
        if (got == ATTO_DEPLOY_INVALID_ARGUMENT) stored.clear(); // the name, which is refused below
        else if (got != ATTO_DEPLOY_OK) stored = "its stored version cannot be read or loaded, so it starts on the built-in one";
        else if (image && !target->begin_with(image, stored)) stored = "its stored version does not fit the built-in one, which it starts on: " + stored;
    }
    const AttoDeployStatusV1 added = atto_deploy_control_add_target_v1(impl_->control, name.c_str(), name.c_str(), &Program::operations, target);
    if (added != ATTO_DEPLOY_OK) { // the name, so nothing was restored under it
        why = limits;
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->programs.pop_back();
        return Status::InvalidArgument;
    }
    why = stored;
    return Status::Ok;
}

VmOpenResult TenantDeploy::open(const std::string& name, VmSpec spec) {
    if (Program* const program = impl_->find(name)) return program->open(std::move(spec));
    VmOpenResult out;
    out.status = Status::InvalidArgument;
    return out;
}

int TenantDeploy::poll(int timeout_ms) {
    const auto end = Clock::now() + milliseconds(timeout_ms);
    for (;;) {
        const auto polling = impl_->endpoint();
        if (!impl_->control || timeout_ms < 0) return -1;
        const bool look = Clock::now() >= impl_->next_look;
        if (look) impl_->next_look = Clock::now() + std::chrono::seconds(1);
        bool late = false;
        for (std::size_t i = 0;; ++i) { // others may open tenants meanwhile, but not add programs
            Program* program = nullptr;
            {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                if (i < impl_->programs.size()) program = impl_->programs[i].get();
            }
            if (!program) break;
            if (look) program->forget_ended();
            if (!program->canary_runs()) late = program->settle(milliseconds(100)) || late;
        }
        const auto left = std::max(milliseconds(0), std::chrono::ceil<milliseconds>(end - Clock::now()));
        // Late tenants are due every 20 ms at most, and a new one can be late without a request. Another thread that
        // offers a program waits for this.
        const int result = atto_deploy_control_poll_v1(impl_->control, static_cast<int>(std::min(left, milliseconds(late ? 20 : 100)).count()));
        if (result != 0 || Clock::now() >= end) return result;
    }
}

bool TenantDeploy::started() {
    const auto polling = impl_->endpoint();
    return impl_->control && atto_deploy_control_started_v1(impl_->control) == ATTO_DEPLOY_OK;
}

} // namespace oreslang::runtime::vm
