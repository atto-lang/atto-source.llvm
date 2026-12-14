#include "oreslang/runtime/ActorMailboxCompletion.hpp"
#include <atomic>
#include <algorithm>
#include <cstddef>
#include <iostream>
#include <set>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

using oreslang::runtime::ActorMailboxCompletion;
using Status = ActorMailboxCompletion::DrainStatus;
#define CHECK(ok) do { if (!(ok)) throw std::runtime_error("mailbox completion model check failed: " #ok); } while (false)

static void randomized_reference_model() {
    constexpr std::size_t WINDOW = 7;
    ActorMailboxCompletion subject(WINDOW);
    std::mt19937_64 rng(0x70A5B0C1D2E3ULL);
    std::map<std::uint64_t, int> receipts; // 0=pending, 1=processed, 2=aborted
    std::size_t preparing = 0;
    std::uint64_t next = 1, watermark = 0, first_aborted = 0;
    for (int step = 0; step < 300000; ++step) {
        const auto operation = rng() % 7;
        const bool may_reserve = (next - 1 - watermark + preparing) < WINDOW;
        if (operation <= 2) {
            CHECK(subject.reserve_prepare() == may_reserve);
            if (may_reserve) ++preparing;
        } else if (operation == 3 && preparing) {
            subject.cancel_prepare();
            --preparing;
        } else if (operation == 4 && preparing) {
            if ((rng() % 5) == 0) {
                bool thrown = false;
                try { (void)subject.publish([](std::uint64_t) {
                    throw std::runtime_error("fault injected before enqueue");
                }); } catch (const std::runtime_error&) { thrown = true; }
                CHECK(thrown);
                CHECK(subject.snapshot() == next - 1);
            } else {
                const auto sequence = subject.publish([&](std::uint64_t id) {
                    CHECK(id == next);
                });
                CHECK(sequence == next);
                receipts.emplace(next++, 0);
                --preparing;
            }
        } else if (operation >= 5 && !receipts.empty()) {
            const auto index = rng() % receipts.size();
            auto item = receipts.begin();
            std::advance(item, static_cast<long>(index));
            if (item->second == 0) {
                const bool abort = (rng() & 7) == 0;
                subject.complete(item->first, abort);
                item->second = abort ? 2 : 1;
                if (abort && (!first_aborted || item->first < first_aborted))
                    first_aborted = item->first;
                bool duplicate_rejected = false;
                try { subject.complete(item->first, !abort); }
                catch (const std::logic_error&) { duplicate_rejected = true; }
                CHECK(duplicate_rejected);
            }
        }
        while (!receipts.empty() && receipts.begin()->first == watermark + 1
               && receipts.begin()->second != 0) {
            watermark = receipts.begin()->first;
            receipts.erase(receipts.begin());
        }
        CHECK(subject.snapshot() == next - 1);
        CHECK(subject.watermark() == watermark);
        CHECK(next - 1 - watermark + preparing <= WINDOW);
        if (next > 1) {
            const std::uint64_t target = rng() % next;
            const auto expected = watermark < target ? Status::Pending
                : first_aborted && first_aborted <= target ? Status::Aborted
                : Status::Delivered;
            CHECK(subject.drain_status(target) == expected);
            CHECK(subject.completed_through(target) == (expected == Status::Delivered));
        }
    }
}

static void concurrent_publish_and_out_of_order_terminal_ack() {
    constexpr int PRODUCERS = 4, CONSUMERS = 4, EACH = 12500;
    constexpr std::uint64_t TOTAL = PRODUCERS * EACH;
    ActorMailboxCompletion subject(128);
    std::mutex pending_mutex;
    std::deque<std::uint64_t> pending;
    std::atomic<int> produced{0}, consumed{0};
    std::vector<std::thread> threads;
    for (int p = 0; p < PRODUCERS; ++p) {
        threads.emplace_back([&] {
            for (int i = 0; i < EACH; ++i) {
                while (!subject.reserve_prepare()) std::this_thread::yield();
                auto seq = subject.publish([&](std::uint64_t seq) {
                    std::lock_guard<std::mutex> g(pending_mutex);
                    pending.push_back(seq);
                });
                CHECK(seq <= TOTAL);
                ++produced;
            }
        });
    }
    for (int c = 0; c < CONSUMERS; ++c) {
        threads.emplace_back([&, c] {
            for (;;) {
                std::uint64_t seq = 0;
                {
                    std::lock_guard<std::mutex> g(pending_mutex);
                    if (!pending.empty()) {
                        if (c % 2) {
                            seq = pending.back(); pending.pop_back();
                        } else {
                            seq = pending.front(); pending.pop_front();
                        }
                    }
                }
                if (seq) {
                    subject.complete(seq, seq % 997 == 0);
                    ++consumed;
                } else if (consumed.load() == static_cast<int>(TOTAL)
                           && produced.load() == static_cast<int>(TOTAL)) break;
                else std::this_thread::yield();
            }
        });
    }
    for (auto& thread : threads) thread.join();
    CHECK(produced == TOTAL && consumed == TOTAL);
    CHECK(subject.snapshot() == TOTAL && subject.watermark() == TOTAL);
    CHECK(subject.drain_status(TOTAL) == Status::Aborted);
    CHECK(subject.drain_status(1) == Status::Delivered);
    CHECK(subject.reserve_prepare());
    subject.cancel_prepare();
}


namespace bounded_replay {
enum class Kind { reserve, cancel, publish, fault, ack, abort };
struct Event { Kind kind; std::uint64_t sequence = 0; };
struct Oracle {
    std::vector<int> history;
    std::size_t preparing = 0;
    std::size_t watermark() const {
        return static_cast<std::size_t>(std::find(history.begin(), history.end(), 0) - history.begin());
    }
    Status drain(std::size_t target) const {
        if (watermark() < target) return Status::Pending;
        const auto end = history.begin() + static_cast<std::ptrdiff_t>(target);
        return std::find(history.begin(), end, 2) != end ? Status::Aborted : Status::Delivered;
    }
    auto key() const { return std::make_pair(history, preparing); }
};
enum class Result { ok, full, invalid, fault };

static Result step(Oracle& s, Event e, std::size_t window) {
    switch (e.kind) {
        case Kind::reserve:
            if (s.history.size() - s.watermark() + s.preparing >= window) return Result::full;
            ++s.preparing; return Result::ok;
        case Kind::cancel:
            CHECK(s.preparing > 0); --s.preparing; return Result::ok;
        case Kind::publish:
            if (!s.preparing) return Result::invalid;
            s.history.push_back(0); --s.preparing; return Result::ok;
        case Kind::fault:
            return s.preparing ? Result::fault : Result::invalid;
        case Kind::ack: case Kind::abort:
            if (!e.sequence || e.sequence > s.history.size() ||
                s.history[static_cast<std::size_t>(e.sequence - 1)] != 0) return Result::invalid;
            s.history[static_cast<std::size_t>(e.sequence - 1)] = e.kind == Kind::abort ? 2 : 1;
            return Result::ok;
    }
    throw std::logic_error("unknown oracle event");
}

struct InjectedFault final {};
static Result execute(ActorMailboxCompletion& subject, Event e, std::uint64_t next) {
    switch (e.kind) {
        case Kind::reserve:
            return subject.reserve_prepare() ? Result::ok : Result::full;
        case Kind::cancel:
            subject.cancel_prepare(); return Result::ok;
        case Kind::publish: case Kind::fault: {
            unsigned calls = 0;
            try {
                auto published = subject.publish([&](std::uint64_t n) {
                    ++calls; CHECK(n == next);
                    if (e.kind == Kind::fault) throw InjectedFault{};
                });
                CHECK(calls == 1 && published == next);
                return Result::ok;
            } catch (const InjectedFault&) {
                CHECK(calls == 1); return Result::fault;
            } catch (const std::logic_error&) {
                CHECK(calls == 0); return Result::invalid;
            }
        }
        case Kind::ack: case Kind::abort:
            try { subject.complete(e.sequence, e.kind == Kind::abort); return Result::ok; }
            catch (const std::logic_error&) { return Result::invalid; }
    }
    throw std::logic_error("unknown concrete event");
}
static void check_observations(ActorMailboxCompletion& subject, const Oracle& s) {
    CHECK(subject.snapshot() == s.history.size());
    CHECK(subject.watermark() == s.watermark());
    for (std::size_t n=0;n<=7;++n) {
        if (n <= s.history.size()) {
            CHECK(subject.drain_status(n) == s.drain(n));
            CHECK(subject.completed_through(n) == (s.drain(n) == Status::Delivered));
        } else {
            bool denied = false;
            try { (void)subject.drain_status(n); }
            catch (const std::invalid_argument&) { denied = true; }
            CHECK(denied);
        }
    }
}

static void run() {
    struct Node { Oracle state; std::vector<Event> path; };
    std::vector<Event> events{{Kind::reserve},{Kind::cancel},{Kind::publish},{Kind::fault}};
    for (std::uint64_t n=0;n<=7;++n) {
        events.push_back({Kind::ack,n}); events.push_back({Kind::abort,n});
    }
    std::size_t states=0, comparisons=0;
    for (std::size_t window=1;window<=3;++window) {
        std::vector<Node> work{{Oracle{}, {}}};
        std::set<std::pair<std::vector<int>,std::size_t>> seen;
        seen.insert(work.front().state.key());
        for (std::size_t i=0;i<work.size();++i) {
            const auto node=work[i];
            for (auto event : events) {
                // cancel_prepare without a reservation intentionally terminates.
                // Six publications are a bounded exploration horizon, not a
                // claim that actual uint64 exhaustion is reached.
                if (event.kind==Kind::cancel && !node.state.preparing) continue;
                if (event.kind==Kind::publish && node.state.preparing &&
                    node.state.history.size()==6) continue;
                ActorMailboxCompletion actual(window);
                Oracle replay;
                for (auto old : node.path) {
                    const auto next=static_cast<std::uint64_t>(replay.history.size())+1;
                    const auto expected=step(replay,old,window);
                    CHECK(execute(actual,old,next)==expected);
                }
                CHECK(replay.key()==node.state.key());
                auto nextState=node.state;
                const auto expected=step(nextState,event,window);
                const auto next=static_cast<std::uint64_t>(node.state.history.size())+1;
                CHECK(execute(actual,event,next)==expected);
                check_observations(actual,nextState);
                ++comparisons;
                if (seen.insert(nextState.key()).second) {
                    auto trace=node.path; trace.push_back(event);
                    work.push_back({std::move(nextState),std::move(trace)});
                }
            }
        }
        states+=work.size();
    }
    CHECK(states==1935 && comparisons==37281);
    std::cout<<"PASS concrete completion ring states=1935 comparisons=37281 drain_targets=298248 HOST_ONLY\n";
}
} // namespace bounded_replay

int main() {
    bounded_replay::run();
    randomized_reference_model();
    concurrent_publish_and_out_of_order_terminal_ack();
}
