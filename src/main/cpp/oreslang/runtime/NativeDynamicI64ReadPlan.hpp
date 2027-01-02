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
#include <mutex>
#include <functional>
#include <optional>
#include <stdexcept>
#include <vector>
#include <span>
#include <variant>
#include <type_traits>

namespace oreslang::runtime {

// One scheduler lane owns edits, wait handles, pumping and destruction.
// Channel producers may be concurrent. Their callbacks may enqueue an owner turn.
// This host adapter allocates on admission. It is not a hard-RT profile.
template<std::size_t Capacity, std::size_t Waiters,
         std::size_t MaxArms = 256, std::size_t MaxPending = 64>
class NativeDynamicI64ReadPlan final {
    static_assert(MaxArms > 0 && MaxArms <= 256 && MaxPending > 0 && MaxPending <= 64);
public:
    using Channel = NativeSelectableI64Channel<Capacity, Waiters>;
    using Key = std::int64_t;
    // Retaining an identity never pins a generation or its channels.
    using ArmHandle = std::shared_ptr<const Key>;
    // Copy-only typed endpoints keep their representation private. Only
    // the plan may project them onto the existing atomic i64 coordinator.
    template<class T> class Input final {
        static_assert(std::is_same_v<T,bool> || std::is_same_v<T,std::int64_t>);
        friend class NativeDynamicI64ReadPlan;
        const std::shared_ptr<Channel> channel_ = std::make_shared<Channel>();
    public:
        bool try_write(T value) const { return channel_->try_write(static_cast<std::int64_t>(value)); }
        template<class U> bool try_write(U) const = delete;
        bool close() const { return channel_->close(); }
        std::size_t size() const { return channel_->size(); }
    };
    struct Part { std::size_t index; std::int64_t value; };
    struct Result {
        Key key;
        std::size_t index;
        std::uint64_t version;
        typename Channel::ReadResult read{};
        bool timeout = false;
        std::optional<typename Channel::WriteStatus> write{};
        std::size_t count = 0;
        std::array<Part,64> parts{};
        std::uint64_t bool_mask = 0;
        std::optional<std::variant<std::int64_t,bool>> member(std::size_t ordinal) const {
            if (ordinal>=64 || count>parts.size()) throw std::out_of_range("invalid select membership");
            for (std::size_t rank=0; rank<count; ++rank)
                if (parts[rank].index==ordinal) return payload(rank);
            return std::nullopt;
        }
        // Rank indexes the compact winner list. The source ordinal, not
        // the rank, determines which decoder applies to a selected value.
        std::variant<std::int64_t,bool> payload(std::size_t rank) const {
            if (rank>=count || rank>=parts.size()) throw std::out_of_range("absent select member");
            const auto [ordinal,value]=parts[rank];
            if (ordinal>=64) throw std::out_of_range("invalid select ordinal");
            if (!(bool_mask & (std::uint64_t{1}<<ordinal))) return value;
            if (value!=0 && value!=1) throw std::domain_error("invalid Boolean payload");
            return value==1;
        }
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
    struct Group final : Operation {
        std::vector<Channel*> sources;
        std::vector<typename Channel::NotificationBatch> batches;
        std::size_t quorum;
        Group(const Sources& list, std::size_t q) : batches(list.size()), quorum(q) {
            sources.reserve(list.size());
            for (const auto& source:list) sources.push_back(source.get());
        }
        Status attempt(Result& out) override {
            const auto r=Channel::try_read_group_deferred(sources,quorum,batches);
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
        std::uint64_t bool_mask = 0;
        ArmHandle identity=std::make_shared<const Key>(key);
        bool paused = false;
        std::optional<std::int64_t> send{};
        std::optional<std::chrono::steady_clock::time_point> deadline{};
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
    // A scheduler ticket belongs to exactly one park attempt. Synchronize
    // retirement with any in-flight enqueue before releasing scheduler state.
    struct Wake {
        std::mutex lock;
        std::function<void()> enqueue;
        explicit Wake(std::function<void()> fn) : enqueue(std::move(fn)) {}
        void finish() noexcept {
            std::function<void()> fn;
            {
                std::lock_guard guard(lock);
                fn.swap(enqueue);
                if (fn) fn();
            }
        }
    };
    struct Signal {
        std::atomic<bool> raised{false};
        std::mutex lock;
        std::weak_ptr<Wake> ticket;
        void notify() noexcept {
            std::shared_ptr<Wake> wake;
            {
                std::lock_guard guard(lock);
                raised.store(true,std::memory_order_release);
                wake=ticket.lock();
            }
            if (wake) wake->finish();
        }
        void bind(const std::shared_ptr<Wake>& wake) noexcept {
            std::lock_guard guard(lock);
            ticket=wake;
        }
    };
    // A physical subscription may be shared by old and proposed frames
    // of the same invocation while an edit is being prepared.
    struct Binding {
        // A callback captured before rollback/removal may still run. It
        // must only signal the physical registration that issued it.
        std::shared_ptr<Signal> signal=std::make_shared<Signal>();
        typename Channel::Subscription sub;
        ~Binding() { sub.close(); }
    };
    struct Frame {
        std::shared_ptr<Generation> generation;
        struct Physical { Channel* source; bool writing; std::shared_ptr<Binding> binding; };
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
    class Wait;
    // Single-owner registry, shared by plans on one actor lane. The weak
    // entries preserve admission order and never keep a cancelled offer alive.
    class Lane final : public Channel::RendezvousDomain {
        friend class Wait;
        friend class NativeDynamicI64ReadPlan;
        std::vector<std::weak_ptr<Wait>> offers;
    };
    class Wait final {
        friend class NativeDynamicI64ReadPlan;
        const bool live_;
        bool exhausted_ = false;
        std::optional<std::int64_t> wake_at_;
        std::optional<std::chrono::steady_clock::time_point> timer_;
        std::optional<ReadyDeadlineKind> policy_error_;
        std::unique_ptr<Frame> frame_;
        std::optional<Result> result_;
        std::shared_ptr<Wake> parked_;
        void retire() noexcept {
            if (auto wake=std::move(parked_)) wake->finish();
        }
        const std::shared_ptr<Lane> lane_;
        Wait(bool live,std::shared_ptr<Lane> lane) : live_(live), lane_(std::move(lane)) {}

        // Frames and their arbiters are private to one scheduler lane. Close
        // can race from another thread, so linearize the entire match under
        // the same channel lock order used by buffered combinations.
        bool multi(std::size_t index,std::int64_t tick,Wait* trigger=nullptr) {
            auto& f=*frame_;
            auto& g=*f.generation;
            const auto& a=g.arms[index];
            if (a.policy->next_eligible(tick).kind!=ReadyDeadlineKind::ready) return false;
            struct Offer { std::shared_ptr<Wait> sender; std::size_t slot=0; };
            std::array<Offer,64> chosen{};
            std::array<bool,64> buffered{};
            auto& batches=static_cast<Group&>(*f.groups[index]).batches;
            {
                const auto width=a.sources.size();
                std::array<typename Channel::State*,64> order{};
                for (std::size_t i=0;i<width;++i) order[i]=a.sources[i]->state_.get();
                std::sort(order.begin(),order.begin()+width,std::less<const void*>{});
                std::array<std::unique_lock<std::mutex>,64> locks;
                for (std::size_t i=0;i<width;++i) locks[i]=std::unique_lock(order[i]->mutex);

                // A sender with several send arms contributes at most once.
                // Prefer free senders, then try to reassign earlier inputs.
                std::array<bool,64> seen{};
                auto assign=[&](auto&& self,std::size_t i)->bool {
                    auto& ch=*a.sources[i];
                    if (seen[i] || ch.state_->closed) return false;
                    seen[i]=true;
                    const auto& read=f.physical[f.offsets[index]+i].binding->sub;
                    if (!ch.matches_locked(read,Channel::WaitKind::Read)) return false;
                    for (bool displace:{false,true}) for (auto& ref:lane_->offers) {
                        auto w=ref.lock();
                        if (!w || w.get()==this || !w->pending()) continue;
                        std::size_t old=0;
                        while (old<width && chosen[old].sender!=w) ++old;
                        if ((old<width)!=displace || (displace && seen[old])) continue;
                        auto& sf=*w->frame_;
                        auto& sg=*sf.generation;
                        const auto n=sg.arms.size();
                        for (std::size_t k=0;k<n;++k) {
                            const auto j=(sg.cursor+k)%n;
                            const auto& send=sg.arms[j];
                            if (sf.disabled[j] || !send.send || send.sources.front().get()!=&ch) continue;
                            const auto& write=sf.physical[sf.offsets[j]].binding->sub;
                            if (!ch.matches_locked(write,Channel::WaitKind::Write)) continue;
                            if (displace && !self(self,old)) break;
                            chosen[i]={std::move(w),j};
                            return true;
                        }
                    }
                    return false;
                };
                std::size_t count=0;
                for (std::size_t i=0;i<width && count<a.quorum;++i) {
                    seen.fill(false);
                    auto& ch=*a.sources[i];
                    if (ch.domain()) {
                        if (assign(assign,i)) ++count;
                    } else if (ch.state_->count && ch.matches_locked(
                            f.physical[f.offsets[index]+i].binding->sub,Channel::WaitKind::Read)) {
                        buffered[i]=true;
                        ++count;
                    }
                }
                if (count!=a.quorum) return false;
                // A sender may only initiate a handoff that includes itself.
                if (trigger && std::none_of(chosen.begin(),chosen.end(),
                    [trigger](const auto& o){return o.sender.get()==trigger;})) return false;
                // Capture all queue notifications before spending credit or
                // advancing a single head. All locks remain held through commit.
                std::size_t batch=0;
                try {
                    for (std::size_t i=0;i<width;++i) if (buffered[i]) {
                        auto& ch=*a.sources[i];
                        auto& s=*ch.state_;
                        ch.capture_locked(s.closed && s.count==1 ? s.readers : s.writers,batches[batch++]);
                    }
                } catch (...) {
                    for (auto& b:batches) b=typename Channel::NotificationBatch{};
                    throw;
                }
                if (!a.policy->try_commit(tick,true)) std::terminate();
                Result receipt{a.key,index,g.version};
                for (std::size_t i=0;i<width;++i) {
                    if (buffered[i]) {
                        auto& s=*a.sources[i]->state_;
                        receipt.parts[receipt.count++]={i,s.values[s.head]};
                        s.head=(s.head+1)%Capacity;
                        --s.count;
                        continue;
                    }
                    const auto& [w,j]=chosen[i];
                    if (!w) continue;
                    auto& sg=*w->frame_->generation;
                    const auto& send=sg.arms[j];
                    receipt.parts[receipt.count++]={i,*send.send};
                    w->result_=Result{send.key,j,sg.version};
                    w->result_->write=Channel::WriteStatus::Written;
                    sg.cursor=(j+1)%sg.arms.size();
                }
                result_=receipt;
                g.cursor=(index+1)%g.arms.size();
            }
            auto notifications=std::move(f.groups[index]);
            // Revoke losers outside all locks before any owner can resume.
            frame_.reset();
            for (auto& offer:chosen) if (offer.sender) offer.sender->frame_.reset();
            for (auto& offer:chosen) if (offer.sender) offer.sender->retire();
            retire();
            notifications->dispatch();
            return true;
        }

        bool notify_groups(Channel* ch,std::int64_t tick) {
            for (auto& ref:lane_->offers) {
                auto peer=ref.lock();
                if (!peer || peer.get()==this || !peer->pending()) continue;
                auto& f=*peer->frame_;
                auto& g=*f.generation;
                const auto n=g.arms.size();
                for (std::size_t k=0;k<n;++k) {
                    const auto j=(g.cursor+k)%n;
                    const auto& other=g.arms[j];
                    if (f.disabled[j] || other.deadline) continue;
                    if (std::none_of(other.sources.begin(),other.sources.end(),
                        [&](const auto& src){return src.get()==ch;})) continue;
                    if (!other.make && !other.send) return false; // earlier ordinary pair
                    if (other.make && peer->multi(j,tick,this)) return true;
                }
            }
            return false;
        }

        // Outer registration is reserved. A peer has its own arbiter, and
        // only this lane can mutate either frame. No offer is buffered.
        std::shared_ptr<Wait> pair(const Arm& arm,const typename Channel::Subscription& sub,Result& out) {
            auto& channel=*arm.sources.front();
            for (auto& ref:lane_->offers) {
                auto peer=ref.lock();
                if (!peer || peer.get()==this || !peer->pending()) continue;
                auto& f=*peer->frame_;
                auto& g=*f.generation;
                const auto n=g.arms.size();
                for (std::size_t k=0;k<n;++k) {
                    const auto j=(g.cursor+k)%n;
                    const auto& other=g.arms[j];
                    if (f.disabled[j] || other.deadline || other.make ||
                        bool(arm.send)==bool(other.send) || other.sources.front().get()!=&channel) continue;
                    const auto& opposite=f.physical[f.offsets[j]].binding->sub;
                    if (!f.registrations[j].try_win_if([&]{
                        return arm.send ? channel.claim_pair(opposite,sub) : channel.claim_pair(sub,opposite);
                    })) continue;
                    Result receipt{other.key,j,g.version};
                    auto& sender=arm.send ? out : receipt;
                    auto& receiver=arm.send ? receipt : out;
                    sender.write=Channel::WriteStatus::Written;
                    receiver.read={Channel::ReadStatus::Value,arm.send ? *arm.send : *other.send};
                    peer->result_=receipt;
                    g.cursor=(j+1)%n;
                    return peer;
                }
            }
            return {};
        }

        std::unique_ptr<Frame> prepare(const std::shared_ptr<Generation>& generation) {
            auto next = std::make_unique<Frame>(generation);
            std::array<bool,256> taken{};
            for (std::size_t i=0; i<generation->arms.size(); ++i) {
                const auto& arm=generation->arms[i];
                if (arm.paused) { next->disabled[i]=true; continue; }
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
                            if (!taken[j] && old[j].binding && old[j].source==source.get() &&
                                old[j].writing==arm.send.has_value()) {
                                taken[j]=true;
                                binding=old[j].binding;
                                break;
                            }
                        }
                    }
                    if (!binding) {
                        binding=std::make_shared<Binding>();
                        auto wake=[signal=binding->signal](const auto&) noexcept {
                            signal->notify();
                        };
                        binding->sub=arm.send ? source->subscribe_writable_advisory(wake)
                                              : source->subscribe_readable_advisory(wake);
                    }
                    next->physical.push_back({source.get(),arm.send.has_value(),std::move(binding)});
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
        ~Wait() { retire(); }
        // Owner only. The callback may run inline or on any
        // producer. It must only enqueue, never reenter, wait for the owner
        // or retain this Wait. Resume with pump() before parking again.
        // False means terminal or admission rejected.
        template<class F> bool park(F enqueue) {
            return park_if(std::move(enqueue),[]() noexcept { return true; });
        }
        // Complete all fallible allocation before admitting an external
        // wake. Admission must never reenter and must unwind on rejection.
        template<class F,class Admit> bool park_if(F enqueue,Admit admit) {
            static_assert(std::is_nothrow_invocable_r_v<bool,Admit&>);
            static_assert(std::is_nothrow_invocable_v<F&>);
            if (!pending()) return false;
            if (parked_) throw std::logic_error("wait already parked");
            auto wake=std::make_shared<Wake>(std::move(enqueue));
            if (!admit()) return false;
            parked_=std::move(wake);
            for (const auto& part:frame_->physical)
                if (part.binding) part.binding->signal->bind(parked_);
            // An earlier notification set raised under the binding lock.
            // A later notification observes the ticket. Both may race here.
            if (notified()) parked_->finish();
            return true;
        }
        Wait(const Wait&) = delete;
        Wait& operator=(const Wait&) = delete;
        bool pending() const noexcept { return bool(frame_); }
        auto policy_error() const noexcept { return policy_error_; }
        bool exhausted() const noexcept { return exhausted_; }
        // The owner schedules the next pump at this advisory delay, or sooner
        // on channel notification. Never pay policy credit at timer delivery.
        std::optional<std::int64_t> delay_ms() const noexcept {
            if (!pending()) return std::nullopt;
            std::optional<std::int64_t> delay;
            if (wake_at_) delay=std::max<std::int64_t>(0,*wake_at_-now_ms());
            if (timer_) {
                using namespace std::chrono;
                const auto remaining=ceil<milliseconds>(*timer_-steady_clock::now()).count();
                if (!delay || remaining<*delay) delay=std::max<std::int64_t>(0,remaining);
            }
            return delay;
        }
        bool notified() const noexcept {
            if (!frame_) return false;
            if (timer_ && std::chrono::steady_clock::now()>=*timer_) return true;
            if (wake_at_ && now_ms()>=*wake_at_) return true;
            for (const auto& part:frame_->physical)
                if (part.binding && part.binding->signal->raised.load(std::memory_order_acquire)) return true;
            return false;
        }
        const std::optional<Result>& result() const noexcept { return result_; }
        bool cancel() {
            if (!frame_) return false;
            frame_.reset();
            retire();
            return true;
        }
        bool pump() {
            if (!frame_) return false;
            // Settle even a speculative pump. If the timer already won,
            // the scheduler rejects publication of that exact spent ticket.
            retire();
            // Clear before scanning. A racing producer either becomes visible
            // to try_commit_read or leaves a wake for a later owner turn.
            for (const auto& part:frame_->physical)
                if (part.binding) part.binding->signal->raised.exchange(false,std::memory_order_acq_rel);
            auto& f = *frame_;
            auto& g = *f.generation;
            const auto n = g.arms.size();
            wake_at_.reset();
            timer_.reset();
            const auto now=std::chrono::steady_clock::now();
            std::size_t impossible=0;
            const auto tick=now_ms();
            std::array<ReadyDeadline,MaxArms> gates{};
            for (std::size_t i=0;i<n;++i) {
                if (f.disabled[i]) { if (!live_ || !g.arms[i].paused) ++impossible; continue; }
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
                if (a.make && std::any_of(a.sources.begin(),a.sources.end(),
                        [](const auto& c){return c->domain()!=nullptr;})) {
                    const auto gate=gates[i];
                    if (gate.kind==ReadyDeadlineKind::future) {
                        if (!wake_at_ || gate.tick<*wake_at_) wake_at_=gate.tick;
                    } else if (multi(i,tick)) return true;
                    continue;
                }
                if (a.send && a.sources.front()->domain() &&
                    notify_groups(a.sources.front().get(),tick)) return true;
                Result out{a.key,i,g.version};
                std::shared_ptr<Wait> peer;
                typename Channel::NotificationBatch batch;
                if (!f.registrations[i].try_win_if([&]{
                    if (a.deadline) {
                        if (*a.deadline<=now) { out.timeout=true; return true; }
                        if (!timer_ || *a.deadline<*timer_) timer_=a.deadline;
                        return false;
                    }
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
                    if (a.sources.front()->domain()) {
                        peer=pair(a,sub,out);
                        if (peer) return true;
                        // A concurrent close may have won the pair claim.
                    }
                    if (a.send) {
                        typename Channel::WriteStatus status;
                        if (!a.sources.front()->try_commit_write(sub,*a.send,status,batch)) return false;
                        out.write=status;
                        return true;
                    }
                    return a.sources.front()->try_commit_read(sub,out.read,batch);
                })) continue;
                out.bool_mask=a.bool_mask;
                result_=out;
                g.cursor=(i+1)%n;
                auto group=std::move(f.groups[i]);
                frame_.reset();
                if (peer) {
                    peer->frame_.reset();
                    peer->retire();
                }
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
    std::shared_ptr<Lane> lane_;

    bool editing_ = false;
    bool draft_ = false;
    Handle begin(bool live) {
        if (editing_ || draft_) throw std::logic_error("selection inside plan edit");
        if (!live && std::none_of(generation_->arms.begin(), generation_->arms.end(),
                                  [](const Arm& a){ return !a.paused; })) throw std::logic_error("empty snapshot");
        std::erase_if(active_,[](const auto& ref){
            auto wait = ref.lock();
            return !wait || !wait->pending();
        });
        if (active_.size() >= MaxPending) throw std::overflow_error("pending wait limit");
        Handle wait(new Wait(live,lane_));
        wait->frame_ = wait->prepare(generation_);
        if (lane_) {
            std::erase_if(lane_->offers,[](const auto& ref){
                auto w=ref.lock();
                return !w || !w->pending();
            });
            lane_->offers.push_back(wait);
        }
        active_.push_back(wait);
        wait->pump();
        return wait;
    }

    void publish(std::vector<Arm> arms) {
        if (editing_) throw std::logic_error("mutate the draft only");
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
        // Only committed edits invalidate the parked deadline and arm set.
        // Wake every affected owner before a winning pump can dispatch.
        for (auto& edit : staged) edit.owner->retire();
        for (auto& edit : staged) {
            // Dispatch from an earlier winner may already have edited the plan.
            const auto& w = edit.owner;
            if (w->pending() && w->frame_->generation == next) w->pump();
        }
    }
public:
    NativeDynamicI64ReadPlan() = default;
    explicit NativeDynamicI64ReadPlan(std::shared_ptr<Lane> lane) : lane_(std::move(lane)) {}
    NativeDynamicI64ReadPlan(const NativeDynamicI64ReadPlan&) = delete;
    NativeDynamicI64ReadPlan& operator=(const NativeDynamicI64ReadPlan&) = delete;
    ~NativeDynamicI64ReadPlan() {
        for (auto& ref : active_) if (auto w = ref.lock()) w->cancel();
    }
    std::uint64_t version() const noexcept { return generation_->version; }
    Handle select() { return begin(false); }
    Handle select_live() { return begin(true); }

    // The callback borrows a private draft for this turn. No draft may
    // subscribe, pump or recursively publish to its owner.
    template<class F> bool edit(F&& apply) {
        static_assert(std::is_void_v<std::invoke_result_t<F&, NativeDynamicI64ReadPlan&>>);
        if (editing_ || draft_) throw std::logic_error("nested plan edit");
        NativeDynamicI64ReadPlan draft(lane_);
        draft.draft_=true;
        draft.generation_->arms=generation_->arms;
        editing_=true;
        try { apply(draft); }
        catch (...) { editing_=false; throw; }
        editing_=false;
        if (!draft.version()) return false;
        publish(std::move(draft.generation_->arms));
        return true;
    }

    // Absolute monotonic instant is copied across edits and snapshots.
    void put_after(Key key, std::int64_t ms) {
        if (ms<0 || ms>60000) throw std::invalid_argument("select delay out of range");
        Arm arm{key,{}};
        arm.deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(ms);
        replace(std::move(arm));
    }

    void put(Key key, std::shared_ptr<Channel> source) {
        if (!source) throw std::invalid_argument("null select source");
        replace({key,{std::move(source)}});
    }
    // Capture a copy. Only the winning reservation mutates the queue.
    void put_write(Key key, std::shared_ptr<Channel> source, std::int64_t value) {
        if (!source) throw std::invalid_argument("null select source");
        Arm arm{key,{std::move(source)}};
        arm.send=value;
        replace(std::move(arm));
    }
    // ANY = 1, ALL = N. Intermediate quorums select exactly q inputs.
    template<std::size_t N>
    void put_combination(Key key, const std::array<std::shared_ptr<Channel>,N>& sources,
                         std::size_t quorum, ReadyPolicyConfig config = {}) {
        static_assert(N>=2 && N<=64);
        install_group(key,sources,quorum,config,0);
    }

    void put_group(Key key,std::span<const std::shared_ptr<Channel>> sources,std::size_t quorum) {
        install_group(key,sources,quorum,{},0);
    }

    template<class... T>
    void put_typed(Key key, std::size_t quorum, const Input<T>&... inputs) {
        static_assert(sizeof...(T)>=2 && sizeof...(T)<=64);
        std::uint64_t mask=0;
        std::size_t ordinal=0;
        ((mask |= std::uint64_t{std::is_same_v<T,bool>} << ordinal++), ...);
        install_group(key,std::array{inputs.channel_...},quorum,ReadyPolicyConfig{},mask);
    }
private:
    void install_group(Key key, std::span<const std::shared_ptr<Channel>> sources,
                       std::size_t quorum, ReadyPolicyConfig config, std::uint64_t mask) {
        if (sources.size()<2 || sources.size()>64 || !quorum || quorum>sources.size()) throw std::invalid_argument("invalid quorum");
        for (std::size_t j=0;j<sources.size();++j) {
            if (!sources[j] || std::find(sources.begin(),sources.begin()+j,sources[j])!=sources.begin()+j)
                throw std::invalid_argument("distinct select sources required");
        }
        auto policy=std::make_shared<Policy>(config);
        if (policy->probe(0)==ReadyDecision::invalid) throw std::invalid_argument("invalid read policy");
        replace({key,Sources(sources.begin(),sources.end()),quorum,
            [](const Sources& list, std::size_t q) -> std::unique_ptr<Operation> {
                return std::make_unique<Group>(list,q);
            },std::move(policy),mask});
    }
private:
    void replace(Arm next) {
        for (const auto& ch:next.sources) {
            if (!ch->domain()) continue;
            if (ch->domain()!=lane_.get()) throw std::invalid_argument("foreign rendezvous lane");
        }
        auto arms=generation_->arms;
        auto it=std::find_if(arms.begin(),arms.end(),[&](auto& arm){return arm.key==next.key;});
        if (it!=arms.end()) *it=std::move(next);
        else {
            if (arms.size()==MaxArms) throw std::overflow_error("arm limit");
            arms.push_back(std::move(next));
        }
        std::size_t total=0;
        for (const auto& arm:arms) total+=arm.deadline ? 1 : arm.sources.size();
        if (total>256) throw std::overflow_error("physical endpoint limit");
        publish(std::move(arms));
    }
public:
    ArmHandle arm_handle(Key key) const {
        for (const auto& arm:generation_->arms) if (arm.key==key) return arm.identity;
        return {};
    }
    bool remove_arm(const ArmHandle& handle) {
        if (!handle) return false;
        for (const auto& arm:generation_->arms) {
            const auto& id=arm.identity;
            if (id==handle && !id.owner_before(handle) && !handle.owner_before(id))
                return remove(arm.key);
        }
        return false;
    }
    bool contains(Key key) const {
        return std::any_of(generation_->arms.begin(),generation_->arms.end(),
                           [key](const Arm& a){return a.key==key;});
    }
    std::size_t size() const noexcept { return generation_->arms.size(); }
    bool clear() {
        if (!size()) return false;
        publish({});
        return true;
    }
    bool disable(Key key) { return pause(key,true); }
    bool enable(Key key) { return pause(key,false); }
private:
    bool pause(Key key, bool paused) {
        auto arms=generation_->arms;
        for (auto& arm:arms) if (arm.key==key) {
            if (arm.paused==paused) return false;
            arm.paused=paused;
            publish(std::move(arms));
            return true;
        }
        return false;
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
