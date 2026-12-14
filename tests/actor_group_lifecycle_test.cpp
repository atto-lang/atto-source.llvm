#include "oreslang/runtime/ActorGroupLifecycle.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

using oreslang::runtime::NativeActorGroup;
using oreslang::runtime::NativeActorRef;
using namespace std::chrono_literals;

static void check(bool yes, const char* error) {
    if (!yes) throw std::runtime_error(error);
}

int main() {
    {
        NativeActorGroup implicit(12, 1);
        check(implicit.supervisor_id() == NativeActorGroup::root_supervisor_id,
              "legacy ActorGroup must be root-supervised from construction");
        NativeActorGroup explicit_group(12, 1, 303);
        check(explicit_group.supervisor_id() == 303,
              "explicit supervisor identity lost at construction");
        explicit_group.close();
        check(explicit_group.supervisor_id() == 303,
              "closed group reassigned its supervisor");

        bool rejects_missing = false;
        try { NativeActorGroup invalid(12, 1, 0); }
        catch (const std::invalid_argument&) { rejects_missing = true; }
        check(rejects_missing, "unsupervised ActorGroup constructor admitted");
        bool rejects_zero_runtime = false;
        try { NativeActorGroup invalid(0, 1, 303); }
        catch (const std::invalid_argument&) { rejects_zero_runtime = true; }
        check(rejects_zero_runtime, "supervisor binding hid invalid runtime");
        bool rejects_zero_capacity = false;
        try { NativeActorGroup invalid(12, 0, 303); }
        catch (const std::invalid_argument&) { rejects_zero_capacity = true; }
        check(rejects_zero_capacity, "supervisor binding hid zero capacity");
    }
    {
        NativeActorGroup group(100, 2);
        int stop_count = 0;
        NativeActorRef ref = group.adopt(100, 7, 1, [&] { ++stop_count; });
        int callbacks = 0;
        ref.when_ready([&](const auto& result) {
            check(result.ready, "ready should succeed");
            ++callbacks;
        });
        check(callbacks == 0, "unawaited spawn must not wait for startup");
        check(group.worker_count() == 1, "group does not own worker ref");
        check(group.mark_ready(ref), "ready failed to publish");
        ref.when_ready([&](const auto& result) {
            check(result.ready, "already settled readiness changed");
            ++callbacks;
        });
        check(callbacks == 2, "pending/late awaits not both fulfilled");
        ref.get_ready().get();
        check(ref.get_done().wait_for(0ms) == std::future_status::timeout,
              "ready must not imply done");
        check(!group.mark_ready(ref), "duplicate startup should be rejected");

        bool full = false;
        NativeActorRef next = group.adopt(100, 8, 1, [] {});
        try { (void) group.adopt(100, 9, 1, [] {}); }
        catch (const std::logic_error&) { full = true; }
        check(full, "worker capacity not enforced");
        check(group.retire(next, "initializer failed"), "startup failure not retired");
        int late_failure = 0;
        next.when_ready([&](const auto& result) {
            check(!result.ready && result.error == "initializer failed",
                  "late await must see original init failure");
            ++late_failure;
        });
        check(late_failure == 1, "failed actor readiness ticket lost on retirement");
        bool failed_done = false;
        try { next.get_done().get(); }
        catch (const std::runtime_error&) { failed_done = true; }
        check(failed_done, "startup failure must fail done on physical retirement");
        group.close();
        check(stop_count == 1, "group close must stop owned worker exactly once");
        check(group.worker_count() == 0, "closed group retained strong worker refs");
        check(!group.mark_ready(ref), "closed group resurrected startup");
        check(group.closed(), "group is not closed");
        check(ref.get_done().wait_for(0ms) == std::future_status::timeout,
              "group close fabricated actor completion");
        check(group.finalized(ref), "closed group rejected trusted terminal acknowledgment");
        ref.get_done().get();
        check(!group.finalized(ref), "duplicate physical finalization accepted");
    }
    {
        NativeActorGroup group(1, 1);
        bool rejected_foreign = false;
        try { (void) group.adopt(2, 4, 1, [] {}); }
        catch (const std::invalid_argument&) { rejected_foreign = true; }
        check(rejected_foreign, "foreign runtime actor admitted");
        auto first = group.adopt(1, 4, 10, [] {});
        check(group.retire(first, "gone"), "first generation not retired");
        auto replacement = group.adopt(1, 4, 11, [] {});
        check(!group.mark_ready(first), "stale generation mutated replacement");
        check(group.mark_ready(replacement), "new incarnation rejected");
        int callback_count = 0;
        first.when_ready([&](const auto& result) {
            check(!result.ready, "stale ticket was reused after actor ID reuse");
            ++callback_count;
        });
        replacement.when_ready([&](const auto& result) {
            check(result.ready, "new ticket not ready");
            ++callback_count;
        });
        check(callback_count == 2, "incarnation readiness contamination");
        check(!group.finalized(first), "old generation terminated replacement");
        check(group.finalized(replacement), "failed to retire replacement");
        replacement.get_done().get();
    }
    {
        NativeActorGroup group(1, 2);
        int stops = 0;
        auto first = group.adopt(1, 1, 1, [&] { ++stops; });
        auto second = group.adopt(1, 2, 1, [&] { ++stops; });
        int failure_count = 0;
        first.when_ready([&](const auto& value) {
            check(!value.ready, "stopped pre-start actor reported ready");
            ++failure_count;
        });
        second.when_ready([&](const auto& value) {
            check(!value.ready, "stopped pre-start actor reported ready");
            ++failure_count;
        });
        group.stop_workers();
        check(stops == 2, "group stop did not request both workers");
        check(failure_count == 2, "stopped workers left readiness hanging");
        group.close();
        check(stops == 2, "close double-stopped workers");
        check(first.get_done().wait_for(0ms) == std::future_status::timeout,
              "stop fabricated first done");
        check(second.get_done().wait_for(0ms) == std::future_status::timeout,
              "stop fabricated second done");
        check(group.finalized(first, "stopped"), "first terminal acknowledgment rejected");
        check(group.finalized(second, "stopped"), "second terminal acknowledgment rejected");
    }
    {
        // Publish readiness and group close simultaneously. Whichever wins
        // settles exactly once, with no callback under the group mutex.
        for (int round = 0; round < 100; ++round) {
            NativeActorGroup group(1, 1);
            std::atomic<int> stops{0};
            std::atomic<int> observed{0};
            auto ref = group.adopt(1, 42, static_cast<std::uint64_t>(round + 1),
                                   [&] { stops.fetch_add(1); });
            ref.when_ready([&](const auto&) { observed.fetch_add(1); });
            std::thread started([&] { (void) group.mark_ready(ref); });
            std::thread closed([&] { group.close(); });
            started.join();
            closed.join();
            check(observed.load() == 1, "close/start race lost or duplicated readiness");
            check(stops.load() == 1, "close/start race duplicated stop request");
            check(group.worker_count() == 0, "close/start race retained ref");
            check(ref.get_done().wait_for(0ms) == std::future_status::timeout,
                  "close/start race fabricated terminal done");
            check(group.finalized(ref), "close/start race lost terminal ack");
            bool failed_start = false;
            try { ref.get_ready().get(); }
            catch (const std::runtime_error&) { failed_start = true; }
            bool failed_done = false;
            try { ref.get_done().get(); }
            catch (const std::runtime_error&) { failed_done = true; }
            check(failed_start == failed_done,
                  "close/start race lost terminal failure correspondence");
        }
    }
    {
        // Throwing callbacks must never prevent other callbacks or actor stop.
        NativeActorGroup group(1, 3);
        std::atomic<int> stops{0};
        auto first = group.adopt(1, 1, 1, [&] {
            stops.fetch_add(1);
            throw std::runtime_error("stop hook failed");
        });
        auto second = group.adopt(1, 2, 1, [&] { stops.fetch_add(1); });
        int observers = 0;
        first.when_ready([&](const auto&) {
            ++observers;
            throw std::runtime_error("observer failed");
        });
        second.when_ready([&](const auto& result) {
            check(!result.ready, "close accepted uninitialized worker");
            ++observers;
        });
        group.close();
        check(group.closed() && group.worker_count() == 0,
              "close failed to detach all references");
        check(stops.load() == 2, "one throwing stop hook hid another worker");
        check(observers == 2, "one throwing readiness callback hid another");
        group.close();
        check(stops.load() == 2, "second close requested duplicate stop");
        check(group.finalized(first), "first throwing worker not finalized");
        check(group.finalized(second), "second throwing worker not finalized");
    }
    {
        // Reentrant close from a stop hook cannot deadlock or double-stop.
        NativeActorGroup group(1, 2);
        int first_stops = 0, second_stops = 0;
        auto first = group.adopt(1, 1, 1, [&] {
            ++first_stops;
            group.close();
        });
        auto second = group.adopt(1, 2, 1, [&] { ++second_stops; });
        (void) first;
        (void) second;
        group.stop_workers();
        check(group.closed(), "reentrant close not processed");
        check(first_stops == 1 && second_stops == 1,
              "reentrant close duplicated or omitted stop request");
        check(group.finalized(first), "reentrant first failed terminal ack");
        check(group.finalized(second), "reentrant second failed terminal ack");
    }
    {
        // Callbacks may re-enter group methods; no group lock is held.
        NativeActorGroup group(1, 1);
        auto ref = group.adopt(1, 1, 1, [] {});
        bool reentered = false;
        ref.when_ready([&](const auto& result) {
            check(result.ready, "reentrant readiness must be success");
            reentered = group.retire(ref);
        });
        check(group.mark_ready(ref), "callback reentry blocked readiness");
        check(reentered && group.worker_count() == 0,
              "callback was invoked with ActorGroup mutex held");
    }
    {
        // Different groups cannot claim the same live actor, even when the
        // first group has requested stop and detached its worker table.
        NativeActorGroup primary(991, 1), secondary(991, 1);
        auto old = primary.adopt(991, 14, 10, [] {});
        bool duplicate_rejected = false;
        try { (void) secondary.adopt(991, 14, 11, [] {}); }
        catch (const std::logic_error&) { duplicate_rejected = true; }
        check(duplicate_rejected, "cross-group active owner was stolen");
        primary.close();
        check(old.get_done().wait_for(0ms) == std::future_status::timeout,
              "cross-group close fabricated done");
        duplicate_rejected = false;
        try { (void) secondary.adopt(991, 14, 11, [] {}); }
        catch (const std::logic_error&) { duplicate_rejected = true; }
        check(duplicate_rejected, "cross-group owner stolen after close");
        check(primary.finalized(old), "closed owner unable to acknowledge teardown");
        auto current = secondary.adopt(991, 14, 11, [] {});
        check(!primary.finalized(old), "stale terminal ack accepted");
        check(!primary.mark_ready(current), "foreign supervisor admitted start");
        check(secondary.mark_ready(current), "new owner lost admission");
        check(secondary.finalized(current), "new owner failed physical ack");
        current.get_ready().get();
        current.get_done().get();
    }
    {
        // Stop, close, and late on_start failure must each settle the two
        // lifecycle futures exactly once, without pretending stop is done.
        for (int round = 0; round < 200; ++round) {
            NativeActorGroup group(992, 1);
            std::atomic<int> stops{0};
            auto ref = group.adopt(992, 22, static_cast<std::uint64_t>(round + 1),
                                   [&] { ++stops; });
            std::thread stopper([&] { group.stop_workers(); });
            std::thread closer([&] { group.close(); });
            stopper.join();
            closer.join();
            check(stops == 1, "concurrent stop/close duplicated stop callback");
            check(ref.get_done().wait_for(0ms) == std::future_status::timeout,
                  "stop and close fabricated finalization");
            check(group.finalized(ref, "startup failed"),
                  "late startup failure rejected after close");
            check(!group.finalized(ref, "duplicated"),
                  "duplicate startup failure acknowledged");
            check(ref.get_ready().wait_for(0ms) == std::future_status::ready,
                  "startup failure stranded ready future");
            check(ref.get_done().wait_for(0ms) == std::future_status::ready,
                  "startup failure stranded done future");
            bool ready_failed = false, done_failed = false;
            try { ref.get_ready().get(); }
            catch (const std::runtime_error&) { ready_failed = true; }
            try { ref.get_done().get(); }
            catch (const std::runtime_error&) { done_failed = true; }
            check(ready_failed && done_failed,
                  "terminal startup error was not propagated to both observers");
        }
    }
    {
        // Physical-finalization acknowledgment racing with close does not
        // resurrect a worker or duplicate terminal promise completion.
        for (int round = 0; round < 200; ++round) {
            NativeActorGroup group(993, 1);
            auto ref = group.adopt(993, 99, static_cast<std::uint64_t>(round + 1),
                                   [] {});
            std::thread closed([&] { group.close(); });
            std::thread finished([&] {
                (void) group.finalized(ref, "initialization failed");
            });
            closed.join();
            finished.join();
            check(ref.get_ready().wait_for(0ms) == std::future_status::ready,
                  "close/finalize race left readiness unresolved");
            check(ref.get_done().wait_for(0ms) == std::future_status::ready,
                  "close/finalize race left done unresolved");
            check(!group.finalized(ref), "close/finalize race admitted duplicate");
        }
    }
    {
        // A failure before on_start completion has a failed done, even when
        // a host finalizer reports physical quiescence without extra error.
        NativeActorGroup group(994, 1);
        auto ref = group.adopt(994, 3, 1, [] {});
        check(group.finalized(ref), "pre-ready physical acknowledgment missing");
        bool ready_failed = false, done_failed = false;
        try { ref.get_ready().get(); }
        catch (const std::runtime_error&) { ready_failed = true; }
        try { ref.get_done().get(); }
        catch (const std::runtime_error&) { done_failed = true; }
        check(ready_failed && done_failed,
              "uninitialized actor must fail both ready and done");
    }

    {
        // The actual current-main NativeActorGroup owns the reserved CONTROL
        // lane; GPU producer callbacks can enqueue but cannot run user code.
        NativeActorGroup group(1201, 2);
        auto a = group.adopt(1201, 1, 1, [] {});
        auto b = group.adopt(1201, 2, 1, [] {});
        check(group.mark_ready(a) && group.mark_ready(b), "CONTROL workers not ready");
        std::atomic<int> executed{0};
        std::thread producer([&] {
            check(group.enqueue_control(a, [&] { ++executed; }), "producer CONTROL enqueue failed");
        });
        producer.join();
        check(executed == 0, "producer ran actor handler on callback thread");
        check(group.has_pending_control(a), "reserved CONTROL slot missing");
        check(!group.enqueue_control(a, [] {}), "CONTROL slot accepted over capacity");
        check(!group.finalized(a), "actor finalized with reserved CONTROL");
        check(group.run_control_turn(a) == NativeActorGroup::ControlTurn::executed,
              "scheduler did not admit CONTROL");
        check(executed == 1, "actor callback did not run on scheduler turn");
        check(group.run_control_turn(a) == NativeActorGroup::ControlTurn::idle,
              "CONTROL queue not cleared");
        check(group.finalized(a) && group.finalized(b), "CONTROL actors not finalized");
        a.get_done().get(); b.get_done().get();
    }
    {
        NativeActorGroup group(1202, 2);
        auto a = group.adopt(1202, 1, 1, [] {});
        auto b = group.adopt(1202, 2, 1, [] {});
        check(group.mark_ready(a) && group.mark_ready(b), "CONTROL workers not ready");
        std::promise<void> entered, release;
        auto gate = release.get_future().share();
        check(group.enqueue_control(a, [&] {
            entered.set_value();
            gate.wait();
        }), "unable to enqueue controlled long turn");
        check(group.enqueue_control(b, [] {}), "unable to enqueue second actor CONTROL");
        std::thread carrier([&] {
            check(group.run_control_turn(a) == NativeActorGroup::ControlTurn::executed,
                  "first carrier rejected CONTROL turn");
        });
        entered.get_future().wait();
        // Two distinct actors are independent lanes; parent/user single-flight
        // must not impose a group-global throughput bottleneck.
        check(group.run_control_turn(b) == NativeActorGroup::ControlTurn::executed,
              "different actor CONTROL was serialized behind unrelated actor");
        check(!group.finalized(a), "active CONTROL bypassed physical finalization gate");
        release.set_value();
        carrier.join();
        check(group.finalized(a) && group.finalized(b), "CONTROL not quiescent");
    }
    {
        // Normal user code and CONTROL share the SAME target actor lane,
        // regardless of carrier migration. CONTROL admission has priority
        // once reserved; unrelated actors remain parallel.
        NativeActorGroup group(1204, 2);
        auto a = group.adopt(1204, 1, 1, [] {});
        auto b = group.adopt(1204, 2, 1, [] {});
        check(group.mark_ready(a) && group.mark_ready(b), "normal/control actors not ready");
        std::promise<void> entered, release;
        auto gate = release.get_future().share();
        std::atomic<int> normal{0}, control{0}, other{0};
        std::thread carrier([&] {
            check(group.run_user_turn(a, [&] {
                ++normal;
                entered.set_value();
                gate.wait();
            }) == NativeActorGroup::UserTurn::executed, "normal actor turn rejected");
        });
        entered.get_future().wait();
        check(!group.finalized(a), "physical release crossed active normal actor turn");
        check(group.enqueue_control(a, [&] { ++control; }), "CONTROL reserve during normal failed");
        check(group.run_control_turn(a) == NativeActorGroup::ControlTurn::busy,
              "parent CONTROL overlapped active normal turn");
        check(group.run_user_turn(a, [] {}) == NativeActorGroup::UserTurn::busy,
              "second ordinary turn ran concurrently on same actor");
        check(group.run_user_turn(b, [&] { ++other; })
                  == NativeActorGroup::UserTurn::executed,
              "unrelated actor could not run concurrently");
        release.set_value();
        carrier.join();
        check(normal == 1 && other == 1 && control == 0, "logical turn accounting drift");
        check(group.run_user_turn(a, [] {}) == NativeActorGroup::UserTurn::busy,
              "new ordinary turn bypassed reserved CONTROL priority");
        check(group.run_control_turn(a) == NativeActorGroup::ControlTurn::executed,
              "reserved parent CONTROL did not resume after normal turn");
        check(control == 1, "CONTROL executed more than once");
        check(group.run_user_turn(a, [&] { ++normal; })
                  == NativeActorGroup::UserTurn::executed,
              "ordinary actor turn was not re-admitted after CONTROL");
        check(normal == 2, "post-CONTROL ordinary actor turn missing");
        check(group.finalized(a) && group.finalized(b),
              "quiescent actors were not finalized");
        check(group.run_user_turn(a, [] {}) == NativeActorGroup::UserTurn::retired,
              "retired actor accepted stale normal admission");
    }
    {
        // Exceptions cannot strand the actor's logical lane.
        NativeActorGroup group(1205, 1);
        auto a = group.adopt(1205, 1, 1, [] {});
        check(group.mark_ready(a), "exception actor not ready");
        check(group.enqueue_control(a, [] { throw std::runtime_error("CONTROL panic"); }),
              "exception CONTROL reserve failed");
        bool threw = false;
        try { (void)group.run_control_turn(a); }
        catch (const std::runtime_error&) { threw = true; }
        check(threw, "CONTROL failure did not propagate");
        check(group.run_user_turn(a, [] {}) == NativeActorGroup::UserTurn::executed,
              "failed CONTROL stranded logical lane");
        check(group.finalized(a), "failed CONTROL blocked terminal finalization");
    }
    {
        NativeActorGroup group(1203, 1);
        auto a = group.adopt(1203, 1, 1, [] {});
        check(group.mark_ready(a), "CONTROL close actor not ready");
        check(group.enqueue_control(a, [] {}), "CONTROL could not reserve");
        group.close();
        check(a.control_delivery_lost(), "close silently dropped terminal CONTROL");
        check(group.finalized(a), "closed group could not retire discarded CONTROL");
        a.get_done().get();
    }


    {
        // Runtime owns a token independent of the group object. Destroying a
        // closed group must not strand actor identity, readiness or DONE.
        std::optional<NativeActorGroup::RuntimeFinalizer> finalizer;
        std::optional<NativeActorRef> original;
        {
            NativeActorGroup group(8101, 1);
            auto worker = group.adopt(8101, 9, 41, [] {});
            original.emplace(worker);
            finalizer.emplace(group.runtime_finalizer(worker));
            check(!finalizer->finalized(),
                  "runtime finalizer bypassed live group ownership");
            check(group.mark_ready(worker), "runtime finalizer actor not ready");
            group.close();
            check(worker.get_done().wait_for(0ms) == std::future_status::timeout,
                  "group close fabricated physical retirement");
        }
        NativeActorGroup successor(8101, 1);
        bool blocked = false;
        try { (void) successor.adopt(8101, 9, 42, [] {}); }
        catch (const std::logic_error&) { blocked = true; }
        check(blocked, "actor ID reused before runtime physical ack");
        check(finalizer->finalized(), "runtime finalizer lost retired group");
        original->get_ready().get();
        original->get_done().get();
        check(!finalizer->finalized(), "runtime finalizer double-acked DONE");
        auto next = successor.adopt(8101, 9, 42, [] {});
        check(!finalizer->finalized(), "stale finalizer retired new generation");
        check(successor.mark_ready(next), "reused generation not ready");
        check(successor.finalized(next), "reused generation failed to finalize");
        next.get_done().get();
    }
    {
        // Failed startup remains failed after closing and destroying a
        // group, and its completion is settled only on a runtime quiescence
        // acknowledgement rather than on close().
        std::optional<NativeActorGroup::RuntimeFinalizer> finalizer;
        std::optional<NativeActorRef> original;
        int notified = 0;
        {
            NativeActorGroup group(8102, 1);
            auto worker = group.adopt(8102, 2, 3, [] {});
            original.emplace(worker);
            finalizer.emplace(group.runtime_finalizer(worker));
            worker.when_ready([&](const auto& result) {
                check(!result.ready, "closed initializing actor became ready");
                ++notified;
            });
            group.close();
        }
        check(notified == 1, "close lost startup rejection notification");
        check(original->get_done().wait_for(0ms) == std::future_status::timeout,
              "failed startup manufactured DONE without release");
        check(finalizer->finalized(), "late failed-startup ack not accepted");
        bool ready_failed = false, done_failed = false;
        try { original->get_ready().get(); }
        catch (const std::runtime_error&) { ready_failed = true; }
        try { original->get_done().get(); }
        catch (const std::runtime_error&) { done_failed = true; }
        check(ready_failed && done_failed,
              "late failed startup did not fail both lifecycle futures");
    }
    {
        // A trusted runtime finalizer racing with close must not free a
        // still-group-owned actor; retries can succeed once close detaches.
        // This test has no executing carrier work or retained native loans.
        for (int round = 0; round < 64; ++round) {
            const auto runtime = static_cast<std::uint64_t>(8200 + round);
            NativeActorGroup group(runtime, 1);
            auto worker = group.adopt(runtime, 5, 1, [] {});
            auto finalizer = group.runtime_finalizer(worker);
            check(group.mark_ready(worker), "race worker init failed");
            std::atomic<bool> retired{false};
            std::thread runtime_ack([&] {
                for (int attempt = 0; attempt < 100000; ++attempt) {
                    if (finalizer.finalized()) {
                        retired.store(true, std::memory_order_release);
                        return;
                    }
                    std::this_thread::yield();
                }
            });
            group.close();
            runtime_ack.join();
            check(retired.load(std::memory_order_acquire),
                  "runtime finalization raced with close and stayed pending");
            check(!group.finalized(worker), "double finalization accepted");
            worker.get_done().get();
        }
    }
    {
        // stop_workers() also invokes the trusted stop callback outside the
        // group mutex. Once stop has been issued, live-group physical DONE
        // cannot be acknowledged until that callback returns.
        NativeActorGroup group(8300, 1);
        std::promise<void> stop_entered;
        std::promise<void> release_stop;
        auto stop_gate = release_stop.get_future().share();
        auto worker = group.adopt(8300, 1, 1, [&] {
            stop_entered.set_value();
            stop_gate.wait();
        });
        check(group.mark_ready(worker), "live stop barrier actor not ready");

        std::thread stopper([&] { group.stop_workers(); });
        stop_entered.get_future().wait();

        check(!group.finalized(worker),
              "live-group finalized DONE while stop callback still active");
        check(worker.get_done().wait_for(0ms) == std::future_status::timeout,
              "live stop callback did not fence get_done");

        release_stop.set_value();
        stopper.join();

        check(group.finalized(worker),
              "returned live stop callback did not permit physical DONE");
        worker.get_done().get();
    }

    {
        // close() publishes detachment before invoking stop callbacks outside
        // the group mutex. A concurrent runtime finalizer must not treat that
        // intermediate state as physical quiescence or settle get_done().
        NativeActorGroup group(8301, 1);
        std::promise<void> stop_entered;
        std::promise<void> release_stop;
        auto stop_gate = release_stop.get_future().share();
        auto worker = group.adopt(8301, 1, 1, [&] {
            stop_entered.set_value();
            stop_gate.wait();
        });
        auto finalizer = group.runtime_finalizer(worker);
        check(group.mark_ready(worker), "stop-dispatch barrier actor not ready");

        std::thread closer([&] { group.close(); });
        stop_entered.get_future().wait();

        check(!finalizer.ready_for_resource_reclamation(),
              "detachment exposed reclamation while stop callback still active");
        check(!finalizer.finalized(),
              "runtime finalizer settled DONE while stop callback still active");
        check(!group.finalized(worker),
              "group finalizer settled DONE while post-close stop callback still active");
        check(worker.get_done().wait_for(0ms) == std::future_status::timeout,
              "get_done crossed stop callback completion barrier");

        release_stop.set_value();
        closer.join();

        check(finalizer.ready_for_resource_reclamation(),
              "returned stop callback did not open reclamation gate");
        check(finalizer.finalized(),
              "post-stop runtime finalization was not accepted");
        worker.get_done().get();
        check(!finalizer.finalized(), "stop-dispatch barrier allowed duplicate DONE");
    }

    {
        // Close drops undelivered CONTROL work, but only a post-close
        // runtime finalizer can acknowledge physical retirement. Neither
        // token nor close may execute the actor handler inline.
        std::optional<NativeActorGroup::RuntimeFinalizer> finalizer;
        std::optional<NativeActorRef> actor;
        int ran = 0;
        {
            NativeActorGroup group(8103, 1);
            auto worker = group.adopt(8103, 4, 1, [] {});
            actor.emplace(worker);
            finalizer.emplace(group.runtime_finalizer(worker));
            check(group.mark_ready(worker), "CONTROL worker not ready");
            check(group.enqueue_control(worker, [&] { ++ran; }),
                  "CONTROL reservation failed");
            check(!group.finalized(worker), "queued CONTROL was bypassed");
            check(worker.get_done().wait_for(0ms) == std::future_status::timeout,
                  "failed physical ack settled DONE");
            group.close();
        }
        check(ran == 0, "close executed guest CONTROL inline");
        check(actor->control_delivery_lost(), "CONTROL loss unreported");
        check(finalizer->finalized(), "late ack blocked after CONTROL dropped");
        actor->get_done().get();
    }


    {
        // Nonblocking DONE subscriber must enqueue CONTROL, not invoke guest
        // continuation inline on the retiring child's completion thread.
        NativeActorGroup parent(8401, 1);
        auto supervisor = parent.adopt(8401, 1, 1, [] {});
        check(parent.mark_ready(supervisor), "supervisor not ready");
        int resumed = 0;
        int observed = 0;
        std::optional<NativeActorGroup::RuntimeFinalizer> finalizer;
        std::optional<NativeActorRef> child;
        {
            NativeActorGroup children(8402, 1);
            auto worker = children.adopt(8402, 1, 1, [] {});
            child.emplace(worker);
            finalizer.emplace(children.runtime_finalizer(worker));
            check(children.mark_ready(worker), "child not ready");
            worker.when_done([&](const auto& done) {
                check(done.success && done.error.empty(),
                      "successful child DONE reported failure");
                ++observed;
                check(parent.enqueue_control(supervisor, [&] { ++resumed; }),
                      "DONE could not enqueue parent CONTROL continuation");
            });
            children.close();
            check(observed == 0, "close prematurely published DONE callback");
        }
        check(finalizer->finalized(), "late child completion was not accepted");
        check(observed == 1 && resumed == 0,
              "child finalizer ran a guest continuation on host thread");
        check(parent.has_pending_control(supervisor),
              "nonblocking DONE callback did not reserve supervisor CONTROL");
        check(parent.run_control_turn(supervisor) == NativeActorGroup::ControlTurn::executed,
              "scheduler did not run resumed DONE on parent turn");
        check(resumed == 1, "DONE resumed more or fewer than once");
        int late = 0;
        child->when_done([&](const auto& done) {
            check(done.success, "late DONE observer did not see successful result");
            ++late;
        });
        check(late == 1, "late DONE subscription was not settled immediately");
        check(!finalizer->finalized(), "duplicate DONE ack was admitted");
        check(parent.finalized(supervisor), "supervisor could not retire after continuation");
    }
    {
        // Failed child startup propagates to nonblocking DONE subscribers
        // once, even when the group has already been destroyed.
        std::optional<NativeActorGroup::RuntimeFinalizer> finalizer;
        int failed = 0;
        {
            NativeActorGroup group(8403, 1);
            auto child = group.adopt(8403, 1, 1, [] {});
            finalizer.emplace(group.runtime_finalizer(child));
            child.when_done([&](const auto& result) {
                check(!result.success && !result.error.empty(),
                      "failed child DONE lost its terminal error");
                ++failed;
            });
            group.close();
            check(failed == 0, "stop or close fabricated failed DONE");
        }
        check(finalizer->finalized("startup failed"), "failure completion lost");
        check(failed == 1, "terminal error subscriber notified incorrectly");
        check(!finalizer->finalized("duplicate"), "duplicate failure ack accepted");
    }
    {
        // DONE is the reincarnation barrier: once it becomes observable, the
        // old physical ticket is already retired and a strictly newer
        // generation can be admitted immediately under the same logical id.
        NativeActorGroup group(8500, 1);
        auto old = group.adopt(8500, 55, 7, [] {});
        check(group.mark_ready(old), "DONE-order actor not ready");

        std::promise<void> waiter_started;
        std::promise<void> waiter_finished;
        std::atomic<bool> physical_seen{false};
        std::atomic<bool> replacement_admitted{false};
        NativeActorGroup successor(8500, 1);

        std::thread waiter([&] {
            waiter_started.set_value();
            old.get_done().get();
            physical_seen.store(old.physically_done(), std::memory_order_release);
            try {
                auto replacement = successor.adopt(8500, 55, 8, [] {});
                replacement_admitted.store(true, std::memory_order_release);
                check(successor.mark_ready(replacement),
                      "DONE-order replacement not ready");
                check(successor.finalized(replacement),
                      "DONE-order replacement not finalized");
                replacement.get_done().get();
            } catch (...) {
                replacement_admitted.store(false, std::memory_order_release);
            }
            waiter_finished.set_value();
        });

        waiter_started.get_future().wait();
        check(group.finalized(old), "DONE-order physical ack rejected");
        waiter_finished.get_future().wait();
        waiter.join();

        check(physical_seen.load(std::memory_order_acquire),
              "get_done became observable before physical retirement");
        check(replacement_admitted.load(std::memory_order_acquire),
              "same-id newer generation could not admit immediately after DONE");
    }

    {
        // Wire identity is (runtime, actor, generation), not the private
        // shared ticket pointer. Once an incarnation physically retires, the
        // registry must remember its generation forever so the same or an
        // older generation can never be re-adopted.
        NativeActorGroup group(8501, 1);
        auto first = group.adopt(8501, 77, 5, [] {});
        check(group.mark_ready(first), "generation high-water actor not ready");
        check(group.finalized(first), "generation high-water actor not finalized");
        first.get_done().get();

        bool same_rejected = false;
        try { (void) group.adopt(8501, 77, 5, [] {}); }
        catch (const std::logic_error&) { same_rejected = true; }
        check(same_rejected, "retired generation was reused");

        bool older_rejected = false;
        try { (void) group.adopt(8501, 77, 4, [] {}); }
        catch (const std::logic_error&) { older_rejected = true; }
        check(older_rejected, "older generation bypassed retired high-water mark");

        auto next = group.adopt(8501, 77, 6, [] {});
        check(!group.mark_ready(first),
              "stale prior-generation ref mutated replacement incarnation");
        check(group.mark_ready(next), "strictly newer generation not admitted");
        check(!group.finalized(first),
              "stale prior-generation ref finalized replacement incarnation");
        check(group.finalized(next), "new generation could not finalize");
        next.get_done().get();
    }

    {
        // The high-water mark is runtime-global, not group-local. A new
        // supervisor cannot resurrect the same wire generation after transfer
        // or destruction of the previous group.
        NativeActorGroup original(8502, 1);
        auto old = original.adopt(8502, 9, 11, [] {});
        check(original.mark_ready(old), "cross-group generation actor not ready");
        check(original.finalized(old), "cross-group generation actor not finalized");

        NativeActorGroup replacement_group(8502, 1);
        bool stale_rejected = false;
        try { (void) replacement_group.adopt(8502, 9, 11, [] {}); }
        catch (const std::logic_error&) { stale_rejected = true; }
        check(stale_rejected, "new group reused retired wire generation");

        auto replacement = replacement_group.adopt(8502, 9, 12, [] {});
        check(replacement_group.mark_ready(replacement),
              "new group rejected strictly newer generation");
        check(replacement_group.finalized(replacement),
              "new group could not finalize newer generation");
    }


}
