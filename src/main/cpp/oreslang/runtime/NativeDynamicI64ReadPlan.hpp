#pragma once
#include "NativeSelectArbiter.hpp"
#include "NativeSelectableI64Channel.hpp"
#include <algorithm>
#include <atomic>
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
    struct Result {
        Key key;
        std::size_t index;
        std::uint64_t version;
        typename Channel::ReadResult read;
    };
private:
    using Arbiter = NativeSelectArbiter<MaxArms>;
    struct Arm { Key key; std::shared_ptr<Channel> source; };
    struct Generation {
        std::vector<Arm> arms;
        std::uint64_t version = 0;
        std::size_t cursor = 0;
    };
    // A physical subscription may be shared by old and proposed frames
    // of the same invocation while an edit is being prepared.
    struct Binding {
        typename Channel::Subscription sub;
        ~Binding() { sub.close(); }
    };
    struct Frame {
        std::shared_ptr<Generation> generation;
        std::array<std::shared_ptr<Binding>,MaxArms> bindings{};
        std::array<typename Arbiter::Registration,MaxArms> registrations{};
        // Destroy first so cancellation callbacks still have valid slots.
        Arbiter arbiter;
        explicit Frame(std::shared_ptr<Generation> g) : generation(std::move(g)) {}
    };
public:
    class Wait final {
        friend class NativeDynamicI64ReadPlan;
        const bool live_;
        std::shared_ptr<std::atomic<bool>> signal_ = std::make_shared<std::atomic<bool>>(false);
        std::unique_ptr<Frame> frame_;
        std::optional<Result> result_;
        explicit Wait(bool live) : live_(live) {}

        std::unique_ptr<Frame> prepare(const std::shared_ptr<Generation>& generation) {
            auto next = std::make_unique<Frame>(generation);
            std::array<bool,MaxArms> taken{};
            for (std::size_t i=0; i<generation->arms.size(); ++i) {
                auto& binding = next->bindings[i];
                const auto& source = generation->arms[i].source;
                if (frame_) {
                    const auto& old = frame_->generation->arms;
                    for (std::size_t j=0; j<old.size(); ++j) {
                        if (!taken[j] && old[j].source == source) {
                            taken[j] = true;
                            binding = frame_->bindings[j];
                            break;
                        }
                    }
                }
                if (!binding) {
                    binding = std::make_shared<Binding>();
                    binding->sub = source->subscribe_readable_advisory(
                        [signal=signal_](const auto&) noexcept {
                            signal->store(true,std::memory_order_release);
                        });
                }
                auto& reg = next->registrations[i];
                reg = next->arbiter.register_case(i);
                reg.arm([slot=&binding]() noexcept { slot->reset(); });
            }
            return next;
        }
    public:
        Wait(const Wait&) = delete;
        Wait& operator=(const Wait&) = delete;
        bool pending() const noexcept { return bool(frame_); }
        bool notified() const noexcept {
            return pending() && signal_->load(std::memory_order_acquire);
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
            signal_->exchange(false,std::memory_order_acq_rel);
            auto& f = *frame_;
            auto& g = *f.generation;
            const auto n = g.arms.size();
            for (std::size_t k=0; k<n; ++k) {
                const auto i = (g.cursor+k)%n;
                const auto& a = g.arms[i];
                typename Channel::ReadResult read;
                typename Channel::NotificationBatch batch;
                if (!f.registrations[i].try_win_if([&]{
                    return a.source->try_commit_read(f.bindings[i]->sub,read,batch);
                })) continue;
                result_ = Result{a.key,i,g.version,read};
                g.cursor = (i+1)%n;
                frame_.reset();
                batch.dispatch();
                return true;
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
        auto arms = generation_->arms;
        auto it = std::find_if(arms.begin(),arms.end(),[key](auto& arm){return arm.key==key;});
        if (it != arms.end()) it->source = std::move(source);
        else {
            if (arms.size() == MaxArms) throw std::overflow_error("arm limit");
            arms.push_back({key,std::move(source)});
        }
        publish(std::move(arms));
    }
    bool remove(Key key) {
        auto arms = generation_->arms;
        if (!std::erase_if(arms,[key](auto& arm){return arm.key==key;})) return false;
        publish(std::move(arms));
        return true;
    }
};
} // namespace oreslang::runtime
