#pragma once
#include "NativeSelectArbiter.hpp"
#include "NativeReadyPolicy.hpp"
#include <chrono>
#include "NativeSelectableI64Channel.hpp"
#include <algorithm>
#include <atomic>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

namespace oreslang::runtime {

// One scheduler lane owns edits, wait handles, pumping and destruction.
// Channel producers may be concurrent. Their callbacks only set a wake bit.
// This host adapter allocates on admission. It is not a hard-RT profile.
template<std::size_t Capacity, std::size_t Waiters,
         std::size_t MaxArms = 256, std::size_t MaxPending = 64>
class NativeDynamicI64ReadPlan final {
    static_assert(MaxArms > 0 && MaxArms <= 256 && MaxPending > 0 && MaxPending <= 64);
public:
    using Channel = NativeSelectableI64Channel<Capacity, Waiters>;
    using Key = std::int64_t;
    struct Part { std::size_t index; std::int64_t value; };
    struct Result {
        Key key;
        std::size_t index;
        std::uint64_t version;
        typename Channel::ReadResult read{};
        std::size_t count = 0;
        std::array<Part,64> parts{};
    };
private:
    using Arbiter = NativeSelectArbiter<MaxArms>;
    using Sources = std::vector<std::shared_ptr<Channel>>;
    using Status = typename Channel::CombinationStatus;
    struct Operation {
        virtual ~Operation() = default;
        virtual Status attempt(Result&) = 0;
        virtual void dispatch() = 0;
    };
    // Allocate every notification batch during admission, before any commit.
    template<std::size_t N> struct Group final : Operation {
        std::array<Channel*,N> sources{};
        std::array<typename Channel::NotificationBatch,N> batches{};
        std::size_t quorum;
        Group(const Sources& list, std::size_t q) : quorum(q) {
            for (std::size_t j=0;j<N;++j) sources[j]=list[j].get();
        }
        Status attempt(Result& out) override {
            const auto r=Channel::try_read_combination_deferred(sources,quorum,batches);
            out.count=r.count;
            for (std::size_t j=0;j<r.count;++j) out.parts[j]={r.indices[j],r.values[j]};
            return r.status;
        }
        void dispatch() override {
            for (std::size_t j=0;j<quorum;++j) batches[j].dispatch();
        }
    };
    using Policy = oreslang::NativeReadyPolicy<256>;
    static std::int64_t now_ms() noexcept {
        using namespace std::chrono;
        static const auto origin=steady_clock::now();
        return duration_cast<milliseconds>(steady_clock::now()-origin).count();
    }
    struct Arm {
        Key key;
        Sources sources;
        std::size_t quorum = 1;
        std::unique_ptr<Operation> (*make)(const Sources&,std::size_t) = nullptr;
        // One activation shared across unchanged descriptors and pinned waits.
        std::shared_ptr<Policy> policy{};
    };
    static bool impossible(const Arm& arm) {
        std::size_t possible=0;
        for (const auto& ch:arm.sources) {
            // After close the queue can only shrink. A positive result is
            // advisory and will be rechecked under the ordered commit locks.
            if ((!ch->closed() || ch->size()) && ++possible>=arm.quorum) return false;
        }
        return true;
    }
    struct Generation {
        std::vector<Arm> arms;
        std::uint64_t version = 0;
        std::size_t cursor = 0;
    };
    // A physical subscription may be shared by old and proposed frames
    // of the same invocation while an edit is being prepared.
    struct Binding {
        // A callback captured before rollback/removal may still run. It
        // must only signal the physical registration that issued it.
        std::shared_ptr<std::atomic<bool>> signal=std::make_shared<std::atomic<bool>>(false);
        typename Channel::Subscription sub;
        ~Binding() { sub.close(); }
    };
    struct Frame {
        std::shared_ptr<Generation> generation;
        struct Physical { Channel* source; std::shared_ptr<Binding> binding; };
        std::vector<Physical> physical;
        std::array<std::size_t,MaxArms> offsets{};
        std::array<bool,MaxArms> disabled{};
        void disable(std::size_t i) noexcept {
            if (disabled[i]) return;
            disabled[i]=true;
            groups[i].reset();
            for (std::size_t j=0;j<generation->arms[i].sources.size();++j)
                physical[offsets[i]+j].binding.reset();
        }
        std::array<std::unique_ptr<Operation>,MaxArms> groups{};
        std::array<typename Arbiter::Registration,MaxArms> registrations{};
        // Destroy first so cancellation callbacks still have valid slots.
        Arbiter arbiter;
        explicit Frame(std::shared_ptr<Generation> g) : generation(std::move(g)) {}
    };
public:
    class Wait final {
        friend class NativeDynamicI64ReadPlan;
        const bool live_;
        bool exhausted_ = false;
        std::optional<std::int64_t> wake_at_;
        std::optional<ReadyDeadlineKind> policy_error_;
        std::unique_ptr<Frame> frame_;
        std::optional<Result> result_;
        explicit Wait(bool live) : live_(live) {}

        std::unique_ptr<Frame> prepare(const std::shared_ptr<Generation>& generation) {
            auto next = std::make_unique<Frame>(generation);
            std::array<bool,256> taken{};
            for (std::size_t i=0; i<generation->arms.size(); ++i) {
                const auto& arm=generation->arms[i];
                if (arm.make) {
                    const auto gate=arm.policy->next_eligible(now_ms());
                    if (gate.kind==ReadyDeadlineKind::exhausted ||
                        ((gate.kind==ReadyDeadlineKind::ready || gate.kind==ReadyDeadlineKind::future)
                         && impossible(arm))) {
                        next->disabled[i]=true;
                        continue;
                    }
                    next->groups[i]=arm.make(arm.sources,arm.quorum);
                }
                const auto first=next->physical.size();
                next->offsets[i]=first;
                for (const auto& source: arm.sources) {
                    std::shared_ptr<Binding> binding;
                    if (frame_) {
                        const auto& old=frame_->physical;
                        for (std::size_t j=0; j<old.size(); ++j) {
                            if (!taken[j] && old[j].binding && old[j].source==source.get()) {
                                taken[j]=true;
                                binding=old[j].binding;
                                break;
                            }
                        }
                    }
                    if (!binding) {
                        binding=std::make_shared<Binding>();
                        binding->sub=source->subscribe_readable_advisory(
                            [signal=binding->signal](const auto&) noexcept {
                                signal->store(true,std::memory_order_release);
                            });
                    }
                    next->physical.push_back({source.get(),std::move(binding)});
                }
                auto& reg=next->registrations[i];
                reg=next->arbiter.register_case(i);
                reg.arm([frame=next.get(),first,last=next->physical.size()]() noexcept {
                    for (auto j=first;j<last;++j) frame->physical[j].binding.reset();
                });
            }
            return next;
        }
    public:
        Wait(const Wait&) = delete;
        Wait& operator=(const Wait&) = delete;
        bool pending() const noexcept { return bool(frame_); }
        auto policy_error() const noexcept { return policy_error_; }
        bool exhausted() const noexcept { return exhausted_; }
        // The owner schedules the next pump at this advisory delay, or sooner
        // on channel notification. Never pay policy credit at timer delivery.
        std::optional<std::int64_t> delay_ms() const noexcept {
            if (!pending() || !wake_at_) return std::nullopt;
            return std::max<std::int64_t>(0,*wake_at_-now_ms());
        }
        bool notified() const noexcept {
            if (!frame_) return false;
            if (wake_at_ && now_ms()>=*wake_at_) return true;
            for (const auto& part:frame_->physical)
                if (part.binding && part.binding->signal->load(std::memory_order_acquire)) return true;
            return false;
        }
        const std::optional<Result>& result() const noexcept { return result_; }
        bool cancel() {
            if (!frame_) return false;
            frame_.reset();
            return true;
        }
        bool pump() {
            if (!frame_) return false;
            // Clear before scanning. A racing producer either becomes visible
            // to try_commit_read or leaves a wake for a later owner turn.
            for (const auto& part:frame_->physical)
                if (part.binding) part.binding->signal->exchange(false,std::memory_order_acq_rel);
            auto& f = *frame_;
            auto& g = *f.generation;
            const auto n = g.arms.size();
            wake_at_.reset();
            std::size_t impossible=0;
            const auto tick=now_ms();
            std::array<ReadyDeadline,MaxArms> gates{};
            for (std::size_t i=0;i<n;++i) {
                if (f.disabled[i]) { ++impossible; continue; }
                if (!f.groups[i]) continue;
                const auto& arm=g.arms[i];
                const auto gate=arm.policy->next_eligible(tick);
                if (gate.kind==ReadyDeadlineKind::invalid || gate.kind==ReadyDeadlineKind::out_of_range) {
                    policy_error_=gate.kind;
                    frame_.reset();
                    return false;
                }
                gates[i]=gate;
                if (gate.kind==ReadyDeadlineKind::exhausted || NativeDynamicI64ReadPlan::impossible(arm)) {
                    f.disable(i);
                    ++impossible;
                }
            }
            for (std::size_t k=0; k<n; ++k) {
                const auto i=(g.cursor+k)%n;
                if (f.disabled[i]) continue;
                const auto& a=g.arms[i];
                Result out{a.key,i,g.version};
                typename Channel::NotificationBatch batch;
                if (!f.registrations[i].try_win_if([&]{
                    if (f.groups[i]) {
                        const auto gate=gates[i];
                        if (gate.kind==ReadyDeadlineKind::future) {
                            if (!wake_at_ || gate.tick<*wake_at_) wake_at_=gate.tick;
                            return false;
                        }
                        const auto status=f.groups[i]->attempt(out);
                        if (status==Status::Value && !a.policy->try_commit(tick,true))
                            std::terminate(); // internal invariant: same owner and tick
                        if (status==Status::Exhausted) { f.disable(i); ++impossible; }
                        return status==Status::Value;
                    }
                    const auto& sub=f.physical[f.offsets[i]].binding->sub;
                    return a.sources.front()->try_commit_read(sub,out.read,batch);
                })) continue;
                result_=out;
                g.cursor=(i+1)%n;
                auto group=std::move(f.groups[i]);
                frame_.reset();
                if (group) group->dispatch();
                else batch.dispatch();
                return true;
            }
            if (n && impossible==n) {
                exhausted_=true;
                frame_.reset();
            }
            return false;
        }
    };
    using Handle = std::shared_ptr<Wait>;

private:
    std::shared_ptr<Generation> generation_ = std::make_shared<Generation>();
    std::vector<std::weak_ptr<Wait>> active_;

    Handle begin(bool live) {
        if (!live && generation_->arms.empty()) throw std::logic_error("empty snapshot");
        std::erase_if(active_,[](const auto& ref){
            auto wait = ref.lock();
            return !wait || !wait->pending();
        });
        if (active_.size() >= MaxPending) throw std::overflow_error("pending wait limit");
        Handle wait(new Wait(live));
        wait->frame_ = wait->prepare(generation_);
        active_.push_back(wait);
        wait->pump();
        return wait;
    }

    void publish(std::vector<Arm> arms) {
        if (generation_->version == std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("plan version exhausted");
        auto next = std::make_shared<Generation>(
            Generation{std::move(arms),generation_->version+1,generation_->cursor});
        struct Edit { Handle owner; std::unique_ptr<Frame> frame; };
        std::vector<Edit> staged;
        for (auto& ref : active_) {
            if (auto w = ref.lock(); w && w->live_ && w->pending())
                staged.push_back({w,w->prepare(next)});
        }
        // No channel commit until every reservation succeeded. Unwinding
        // before this point closes only newly acquired registrations.
        generation_ = next;
        for (auto& edit : staged) edit.owner->frame_ = std::move(edit.frame);
        for (auto& edit : staged) {
            // Dispatch from an earlier winner may already have edited the plan.
            const auto& w = edit.owner;
            if (w->pending() && w->frame_->generation == next) w->pump();
        }
    }
public:
    NativeDynamicI64ReadPlan() = default;
    NativeDynamicI64ReadPlan(const NativeDynamicI64ReadPlan&) = delete;
    NativeDynamicI64ReadPlan& operator=(const NativeDynamicI64ReadPlan&) = delete;
    ~NativeDynamicI64ReadPlan() {
        for (auto& ref : active_) if (auto w = ref.lock()) w->cancel();
    }
    std::uint64_t version() const noexcept { return generation_->version; }
    Handle select() { return begin(false); }
    Handle select_live() { return begin(true); }

    void put(Key key, std::shared_ptr<Channel> source) {
        if (!source) throw std::invalid_argument("null select source");
        replace({key,{std::move(source)}});
    }
    // ANY = 1, ALL = N. Intermediate quorums select exactly q inputs.
    template<std::size_t N>
    void put_combination(Key key, const std::array<std::shared_ptr<Channel>,N>& sources,
                         std::size_t quorum, ReadyPolicyConfig config = {}) {
        static_assert(N>=2 && N<=64);
        if (!quorum || quorum>N) throw std::invalid_argument("invalid quorum");
        for (std::size_t j=0;j<N;++j) {
            if (!sources[j] || std::find(sources.begin(),sources.begin()+j,sources[j])!=sources.begin()+j)
                throw std::invalid_argument("distinct select sources required");
        }
        auto policy=std::make_shared<Policy>(config);
        if (policy->probe(0)==ReadyDecision::invalid) throw std::invalid_argument("invalid read policy");
        replace({key,Sources(sources.begin(),sources.end()),quorum,
            [](const Sources& list, std::size_t q) -> std::unique_ptr<Operation> {
                return std::make_unique<Group<N>>(list,q);
            },std::move(policy)});
    }
private:
    void replace(Arm next) {
        auto arms=generation_->arms;
        auto it=std::find_if(arms.begin(),arms.end(),[&](auto& arm){return arm.key==next.key;});
        if (it!=arms.end()) *it=std::move(next);
        else {
            if (arms.size()==MaxArms) throw std::overflow_error("arm limit");
            arms.push_back(std::move(next));
        }
        std::size_t total=0;
        for (const auto& arm:arms) total+=arm.sources.size();
        if (total>256) throw std::overflow_error("physical endpoint limit");
        publish(std::move(arms));
    }
public:
    bool remove(Key key) {
        auto arms = generation_->arms;
        if (!std::erase_if(arms,[key](auto& arm){return arm.key==key;})) return false;
        publish(std::move(arms));
        return true;
    }
};
} // namespace oreslang::runtime
