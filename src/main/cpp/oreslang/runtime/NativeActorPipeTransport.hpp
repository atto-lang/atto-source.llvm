#pragma once
#include "oreslang/runtime/ActorPipeContract.hpp"
#include "oreslang/runtime/NativeSupervisorRegistry.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace oreslang::runtime {

/**
 * Host/control transport substrate for a typed supervised actor pipeline.
 *
 * Each edge is a bounded mailbox. All pending writes/reads settle through
 * host-only futures: guest continuation frames must still re-enter on their
 * owning scheduler CONTROL/USER lane, never inline in a producer thread.
 *
 * Does not lower source PipelineExpr or spawn guest actors.
 */
class NativeActorPipeTransport final {
public:
    /** Stable edge identity paired with independent, admission-only status.
     * Never interpret a completed admission Future as consumer execution. */
    struct RouteEdgeReceipt {
        std::size_t edge_index;
        std::string target;
        std::shared_future<void> admission;
    };

    NativeActorPipeTransport(
            NativeSupervisorRegistry& registry,
            const NativeSupervisorRegistry::SupervisorRef& supervisor,
            std::vector<PipeStage> stages, std::size_t edge_capacity,
            std::size_t worker_capacity,
            std::size_t buffered_byte_capacity = 64 * 1024 * 1024,
            std::size_t buffered_message_capacity = 65536,
            std::size_t pending_reader_capacity = 65536)
        : schema_(check_actor_pipeline(stages)),
          max_buffered_bytes_(buffered_byte_capacity),
          max_buffered_messages_(buffered_message_capacity),
          max_pending_readers_(pending_reader_capacity) {
        initialize(registry, supervisor, edge_capacity, worker_capacity);
    }

    /**
     * Fan-out DAG constructor. Every edge is nominally typed, unique, directed
     * and cycle-free. This remains a trusted host transport; guest method
     * lowering must additionally enforce ownership and actor-context rules.
     */
    NativeActorPipeTransport(
            NativeSupervisorRegistry& registry,
            const NativeSupervisorRegistry::SupervisorRef& supervisor,
            std::vector<PipeStage> stages,
            std::vector<PipeConnection> connections,
            std::size_t edge_capacity, std::size_t worker_capacity,
            std::size_t buffered_byte_capacity = 64 * 1024 * 1024,
            std::size_t buffered_message_capacity = 65536,
            std::size_t pending_reader_capacity = 65536)
        : schema_(check_actor_pipeline_graph(stages, connections)),
          max_buffered_bytes_(buffered_byte_capacity),
          max_buffered_messages_(buffered_message_capacity),
          max_pending_readers_(pending_reader_capacity) {
        initialize(registry, supervisor, edge_capacity, worker_capacity);
    }

    NativeActorPipeTransport(const NativeActorPipeTransport&) = delete;
    NativeActorPipeTransport& operator=(const NativeActorPipeTransport&) = delete;

    ~NativeActorPipeTransport() { close(); }

    std::uint64_t group_id() const noexcept { return group_->group_id(); }
    std::uint64_t supervisor_id() const noexcept { return group_->supervisor_id(); }
    std::size_t edge_count() const noexcept { return edges_.size(); }
    bool closed() const noexcept { return closed_.load(std::memory_order_acquire); }
    /** Host-only observation of charged payload bytes (NOT total heap use). */
    std::size_t buffered_payload_bytes() const noexcept {
        return graph_buffered_bytes_.load(std::memory_order_acquire);
    }
    std::size_t buffered_message_count() const noexcept {
        return buffered_message_count_.load(std::memory_order_acquire);
    }
    std::size_t pending_reader_count() const noexcept {
        return pending_reader_count_.load(std::memory_order_acquire);
    }

#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS) || defined(ORES_ACTOR_PIPE_TEST_FAULT_INJECTION)
    // Build-time test seam only. Cannot be invoked from production binaries
    // or from guest Oreslang code; the native scheduler remains authoritative.
    void fail_next_writer_promotion_for_test() noexcept {
        fail_next_promotion_.store(true, std::memory_order_release);
    }
#ifdef ORES_ACTOR_PIPE_TEST_FAULT_INJECTION
    // Compatibility with the parent's isolated promotion fault regression.
    // Both macro names remain restricted to native test executables.
    void test_fail_next_writer_promotion() noexcept {
        fail_next_promotion_.store(true, std::memory_order_release);
    }
#endif

    // Exercise the reservation rollback on both initial queued admission
    // and pending-writer insertion, without modifying production builds.
    void fail_next_buffered_enqueue_for_test() noexcept {
        fail_next_enqueue_.store(true, std::memory_order_release);
    }

    // Fail after graph credit reservation, but before PendingWrite/promise
    // allocation. This proves every partially charged admission refunds both
    // credits, and quota denial does not allocate an unused PendingWrite.
    void fail_next_pending_allocation_for_test() noexcept {
        fail_next_pending_allocation_.store(true, std::memory_order_release);
    }

    // Verify that a failed waiting-reader deque allocation returns the
    // graph-wide reader promise credit without publishing a dangling reader.
    void fail_next_reader_enqueue_for_test() noexcept {
        fail_next_reader_enqueue_.store(true, std::memory_order_release);
    }
#endif

#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS)
    // Build-time test seam only. Cannot be invoked from production binaries
    // or from guest Oreslang code; the native scheduler remains authoritative.
    void fail_next_writer_promotion_for_test() noexcept {
        fail_next_promotion_.store(true, std::memory_order_release);
    }
    // Inject one allocation failure after admission credits have been
    // reserved but before an outgoing payload becomes publicly queued.
    void fail_next_buffered_enqueue_for_test() noexcept {
        fail_next_enqueue_.store(true, std::memory_order_release);
    }
#endif

#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS)
    // Build-time test seam only. Cannot be invoked from production binaries
    // or from guest Oreslang code; the native scheduler remains authoritative.
    void fail_next_writer_promotion_for_test() noexcept {
        fail_next_promotion_.store(true, std::memory_order_release);
    }
    // Inject one allocation failure after admission credits have been
    // reserved but before an outgoing payload becomes publicly queued.
    void fail_next_buffered_enqueue_for_test() noexcept {
        fail_next_enqueue_.store(true, std::memory_order_release);
    }
#endif

    /** Write acknowledgement means mailbox admission, NOT actor execution. */
    std::shared_future<void> write_async(std::size_t edge, std::string payload) {
        // Shared admission and exclusive closure share one barrier. Writes
        // on independent edges proceed concurrently, but none can publish
        // DATA after terminal close begins, even on another edge.
        std::shared_lock<std::shared_mutex> publication(publication_mutex_);
        auto& link = at(edge);
        std::lock_guard<std::mutex> lock(link.mutex);
        if (closed_.load(std::memory_order_acquire) || link.closed)
            return failed_void("native actor pipe is closed");
        if (payload.size() > max_payload_bytes)
            return failed_void("native actor pipe payload exceeds byte budget");
        // A failed writer promotion can leave an empty buffer slot while
        // older writers remain pending. Preserve their admission order and
        // enforce the writer bound regardless of buffer occupancy.
        if (link.readers.empty() && link.writers.size() >= link.capacity)
        // Byte credit covers queued payloads AND pending writers. Even with
        // the 16 MiB per-edge limit, a 4096-edge graph could otherwise retain
        // up to 64 GiB. Reserve a second 64 MiB graph-wide payload credit.
        // Direct handoff to a waiting reader buffers no bytes.
        const bool buffered = link.readers.empty();
        if (buffered &&
                payload.size() > max_edge_buffered_bytes - link.buffered_bytes)
            return failed_void("native actor pipe edge byte credit exhausted");
        // Promotion OOM may free a buffered slot while older writers
        // remain queued. Enforce pending-writer capacity independently of
        // buffer occupancy; a new write must not bypass old reservations.
        if (buffered && link.writers.size() >= link.capacity)
            return failed_void("native actor pipe pending-write budget exceeded");
        // Reject over-budget DATA before allocating a pending-write object,
        // promise, or shared Future. Otherwise even rejected requests consume
        // transient heap under sustained graph quota exhaustion.
        const auto bytes = payload.size();
        if (buffered) {
            if (!reserve_graph_buffered_message())
                return failed_void("native actor pipe graph message budget exhausted");
            if (!reserve_graph_buffered_bytes(bytes)) {
                buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
                return failed_void("native actor pipe graph byte credit exhausted");
            }
        }
        std::shared_ptr<PendingWrite> pending;
        std::shared_future<void> future;
        try {
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS) || defined(ORES_ACTOR_PIPE_TEST_FAULT_INJECTION)
            if (fail_next_pending_allocation_.exchange(false, std::memory_order_acq_rel))
                throw std::bad_alloc();
#endif
            pending = std::make_shared<PendingWrite>(std::move(payload));
            future = pending->promise.get_future().share();
        } catch (...) {
            // Includes OOM in PendingWrite, promise shared state, or share().
            // An awaiting reader is untouched until both objects exist.
            if (buffered) {
                graph_buffered_bytes_.fetch_sub(bytes, std::memory_order_acq_rel);
                buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
            }
            throw;
        }
        if (!buffered) {
            auto recipient = std::move(link.readers.front());
            link.readers.pop_front();
            // Direct handoff releases the graph-wide pending reader promise.
            pending_reader_count_.fetch_sub(1, std::memory_order_acq_rel);
            recipient->set_value(std::move(pending->payload));
            pending->promise.set_value();
            return future;
        }
        // Queued payloads and pending writers both own one reservation.
        // A deque allocation failure must not leak credit or a hidden Future.
        // Preserve FIFO after a failed promotion created a queue gap.
        const bool queued = link.writers.empty()
            && link.messages.size() < link.capacity;
        try {
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS) || defined(ORES_ACTOR_PIPE_TEST_FAULT_INJECTION)
            if (fail_next_enqueue_.exchange(false, std::memory_order_acq_rel))
                throw std::bad_alloc();
#endif
            if (queued)
                link.messages.push_back(std::move(pending->payload));
            else
                link.writers.push_back(std::move(pending));
        } catch (...) {
            graph_buffered_bytes_.fetch_sub(bytes, std::memory_order_acq_rel);
            buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
            throw;
        }
        if (link.messages.size() == link.capacity && buffered
                && link.writers.size() >= link.capacity)
            return failed_void("native actor pipe pending-write budget exceeded");
        auto pending = std::make_shared<PendingWrite>(std::move(payload));
        auto future = pending->promise.get_future().share();
        if (!buffered) {
            auto recipient = std::move(link.readers.front());
            link.readers.pop_front();
            recipient->set_value(std::move(pending->payload));
            pending->promise.set_value();
            return future;
        }
        const auto bytes = pending->payload.size();
        if (!reserve_graph_buffered_message())
            return failed_void("native actor pipe graph message budget exhausted");
        if (!reserve_graph_buffered_bytes(bytes)) {
            buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
            return failed_void("native actor pipe graph byte credit exhausted");
        }
        // Queued payloads and pending writers both own one reservation.
        // A deque allocation failure must not leak credit or a hidden Future.
        const bool queued = link.messages.size() < link.capacity;
        try {
            if (!buffered) {
                auto recipient = std::move(link.readers.front());
                link.readers.pop_front();
                // Direct handoff has fulfilled an outstanding read. Release
                // its global promise slot before publication of the result.
                pending_reader_count_.fetch_sub(1, std::memory_order_acq_rel);
                recipient->set_value(std::move(pending->payload));
                pending->promise.set_value();
            } else if (link.writers.empty() && link.messages.size() < link.capacity) {
                // Never let a new write leapfrog an older pending writer
                // after allocation failure created a temporary buffer gap.
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS)
            if (fail_next_enqueue_.exchange(
                    false, std::memory_order_acq_rel))
                throw std::bad_alloc();
#endif
            if (queued)
                link.messages.push_back(std::move(pending->payload));
            else
                link.writers.push_back(std::move(pending));
        } catch (...) {
            graph_buffered_bytes_.fetch_sub(bytes, std::memory_order_acq_rel);
            buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
            throw;
        }
        if (link.messages.size() == link.capacity && buffered
                && link.writers.size() >= link.capacity)
            return failed_void("native actor pipe pending-write budget exceeded");
        auto pending = std::make_shared<PendingWrite>(std::move(payload));
        auto future = pending->promise.get_future().share();
        if (!buffered) {
            auto recipient = std::move(link.readers.front());
            link.readers.pop_front();
            recipient->set_value(std::move(pending->payload));
            pending->promise.set_value();
            return future;
        }
        const auto bytes = pending->payload.size();
        if (!reserve_graph_buffered_message())
            return failed_void("native actor pipe graph message budget exhausted");
        if (!reserve_graph_buffered_bytes(bytes)) {
            buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
            return failed_void("native actor pipe graph byte credit exhausted");
        }
        // Queued payloads and pending writers both own one reservation.
        // A deque allocation failure must not leak credit or a hidden Future.
        const bool queued = link.messages.size() < link.capacity;
        try {
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS)
            if (fail_next_enqueue_.exchange(
                    false, std::memory_order_acq_rel))
                throw std::bad_alloc();
#endif
            if (queued)
                link.messages.push_back(std::move(pending->payload));
            else
                link.writers.push_back(std::move(pending));
        } catch (...) {
            graph_buffered_bytes_.fetch_sub(bytes, std::memory_order_acq_rel);
            buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
            throw;
        }
        link.buffered_bytes += bytes;
        if (queued) pending->promise.set_value();
        return future;
    }

    /**
     * Host-only, all-or-nothing emission from ONE receive turn to ONE
     * bounded downstream edge. This is not cross-edge forward_all: the DAG
     * fan-out contract reports per-edge partial admission independently.
     *
     * This strict nonblocking path refuses a reader-waiter or pending writer
     * rather than bypassing FIFO or settling a Future before publication.
     * The caller may suspend/retry on a later authorized scheduler turn.
     */
    bool try_write_turn_atomic(
            std::size_t edge, const std::vector<std::string>& payloads) {
        std::shared_lock<std::shared_mutex> publication(publication_mutex_);
        auto& link = at(edge);
        std::lock_guard<std::mutex> lock(link.mutex);
        if (closed_.load(std::memory_order_acquire) || link.closed)
            throw std::logic_error("native actor pipe is closed");
        if (payloads.empty()) return true;
        if (!link.writers.empty() || !link.readers.empty())
            return false; // no admission may pass earlier waiting work
        if (payloads.size() > link.capacity - link.messages.size())
            return false;
        std::size_t bytes = 0;
        for (const auto& payload : payloads) {
            if (payload.size() > max_payload_bytes)
                throw std::invalid_argument("native actor pipe payload exceeds byte budget");
            if (payload.size() >
                    max_edge_buffered_bytes - link.buffered_bytes - bytes)
                return false;
            bytes += payload.size();
        }

        // All potentially throwing copies/allocations finish before any
        // mailbox DATA or message/byte credit becomes publicly visible.
        std::deque<std::string> prepared(link.messages);
        for (const auto& payload : payloads) prepared.push_back(payload);
        if (!reserve_graph_buffered_messages(payloads.size()))
            return false;
        if (!reserve_graph_buffered_bytes(bytes)) {
            buffered_message_count_.fetch_sub(
                payloads.size(), std::memory_order_acq_rel);
            return false;
        }

        // std::deque::swap with equal std::allocator is noexcept. Under
        // the edge lock + close publication barrier this is one commit:
        // no reader observes a prefix and no STOP interleaves with it.
        link.messages.swap(prepared);
        link.buffered_bytes += bytes;
        return true;
    }

    std::shared_future<std::string> read_async(std::size_t edge) {
        // Admission, promise settlement and the close publication share
        // one barrier. A write cannot acknowledge DATA after terminal close
        // has been published, even on a different edge.
        std::shared_lock<std::shared_mutex> publication(publication_mutex_);
        auto& link = at(edge);
        std::lock_guard<std::mutex> lock(link.mutex);
        auto receiver = std::make_shared<std::promise<std::string>>();
        auto future = receiver->get_future().share();
        if (!link.messages.empty()) {
            auto payload = std::move(link.messages.front());
            link.messages.pop_front();
            link.buffered_bytes -= payload.size();
            graph_buffered_bytes_.fetch_sub(payload.size(), std::memory_order_acq_rel);
            buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
            receiver->set_value(std::move(payload));
            // close() publishes cancellation before visiting every edge. An
            // overlapping read may still drain already-admitted data, but
            // must never promote a *pending* writer after that publication.
            // close() will settle the unpromoted writer with an exception.
            if (!closed_.load(std::memory_order_acquire)
                    && !link.closed && !link.writers.empty()) {
                auto waiting = std::move(link.writers.front());
                link.writers.pop_front();
                const auto bytes = waiting->payload.size();
                // A failed deque allocation during promotion must not leak
                // this pending writer's already-reserved byte credits or
                // strand its admission Future. The consumed reader still
                // receives its previously-admitted message.
                try {
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS) || defined(ORES_ACTOR_PIPE_TEST_FAULT_INJECTION)
#ifdef ORES_ACTOR_PIPE_TEST_FAULT_INJECTION
                    if (fail_next_writer_promotion_.exchange(
                // A failed deque allocation during promotion must not leak
                // this pending writer's already-reserved byte credits or
                // strand its admission Future. The consumed reader still
                // receives its previously-admitted message.
                try {
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS)
                    if (fail_next_promotion_.exchange(
                            false, std::memory_order_acq_rel))
                        throw std::bad_alloc();
#endif
                    link.messages.push_back(std::move(waiting->payload));
                } catch (...) {
                    link.buffered_bytes -= bytes;
                    graph_buffered_bytes_.fetch_sub(
                        bytes, std::memory_order_acq_rel);
                    buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
                    try { waiting->promise.set_exception(std::current_exception()); }
                    catch (...) { }
                    link.buffered_bytes -= bytes;
                    graph_buffered_bytes_.fetch_sub(
                        bytes, std::memory_order_acq_rel);
                    buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
                    try {
                        waiting->promise.set_exception(std::current_exception());
                    } catch (...) { }
                    return future;
                }
                waiting->promise.set_value();
            }
        } else if (closed_.load(std::memory_order_acquire) || link.closed) {
            receiver->set_exception(std::make_exception_ptr(
                    std::logic_error("native actor pipe is closed")));
        } else if (!link.writers.empty()) {
            // Multiple failed promotions can leave zero buffered DATA
            // with charged older writers. Deliver the oldest directly:
            // registering a reader would otherwise strand both.
            auto waiting = std::move(link.writers.front());
            link.writers.pop_front();
            const auto bytes = waiting->payload.size();
            link.buffered_bytes -= bytes;
            graph_buffered_bytes_.fetch_sub(bytes, std::memory_order_acq_rel);
            buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
            receiver->set_value(std::move(waiting->payload));
            waiting->promise.set_value();
        } else if (link.readers.size() >= link.capacity) {
            receiver->set_exception(std::make_exception_ptr(
                    std::logic_error("native actor pipe pending-read budget exceeded")));
        } else {
            if (!try_reserve_pending_reader()) {
                receiver->set_exception(std::make_exception_ptr(
                    std::logic_error("native actor pipe global pending-read budget exceeded")));
            } else {
                try {
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS) || defined(ORES_ACTOR_PIPE_TEST_FAULT_INJECTION)
                    if (fail_next_reader_enqueue_.exchange(
                            false, std::memory_order_acq_rel))
                        throw std::bad_alloc();
#endif
                    link.readers.push_back(std::move(receiver));
                } catch (...) {
                    pending_reader_count_.fetch_sub(1, std::memory_order_acq_rel);
                    throw;
                }
            }
        }
        return future;
    }

    /**
     * Transport realization of prospective self.forward_all(value):
     * deliver one independent immutable/copyable payload to each connected
     * consumer. Results are in validated graph-edge order and acknowledge
     * only mailbox admission, NEVER consumer execution.
     *
     * IMPORTANT: This is NOT a transaction. A full/closed edge can fail
     * after other edges accepted a copy. Callers must examine every Future
     * and implement application-level deduplication/compensation as needed.
     */
    std::vector<RouteEdgeReceipt> write_all_report_async(
            const std::string& source, const std::string& payload) {
        const auto& destinations = connected_outlets(source);
        std::vector<RouteEdgeReceipt> results;
        std::vector<std::promise<void>> failure_slots;
        results.reserve(destinations.size());
        failure_slots.reserve(destinations.size());
        // Allocate labels and fallback Future shared states BEFORE publishing
        // any edge. Otherwise std::bad_alloc from one admission can cause
        // a second failure inside catch(...) and discard earlier receipts.
        for (const auto edge : destinations) {
            failure_slots.emplace_back();
            auto fallback = failure_slots.back().get_future().share();
            results.push_back({edge, schema_[edge].target, std::move(fallback)});
        }
        // Fanout is independent, not atomic: every branch keeps its result
        // and each successful Future only acknowledges mailbox admission.
        for (std::size_t i = 0; i < results.size(); ++i) {
            try {
                auto admission = write_async(results[i].edge_index, payload);
                results[i].admission = std::move(admission);
            } catch (...) {
                failure_slots[i].set_exception(std::current_exception());
            }
        }
        return results;
    }

    /** Compatibility host entry point: report futures in approved edge order. */
    std::vector<std::shared_future<void>> write_all_async(
            const std::string& source, const std::string& payload) {
        std::vector<std::shared_future<void>> results;
        // Allocate receipt slots BEFORE any admission. Preserve the report
        // path's per-edge exception-to-Future conversion on partial failure.
        results.reserve(connected_outlets(source).size());
        auto report = write_all_report_async(source, payload);
        for (auto& entry : report)
            results.push_back(std::move(entry.admission));
        return results;
    }

    /** Prospective self.forward(value): never silently choose the first of
     * several connected consumers. Branching requires an explicit policy. */
    std::shared_future<void> write_one_async(
            const std::string& source, std::string payload) {
        const auto& destinations = connected_outlets(source);
        if (destinations.size() != 1)
            throw std::invalid_argument(
                "native actor pipe forward is ambiguous: select a routing policy");
        return write_async(destinations.front(), std::move(payload));
    }

    /** Strict per-source round robin, including routes whose write later
     * blocks or fails. No skip-on-backpressure and no hidden retry. */
    std::shared_future<void> write_round_robin_async(
            const std::string& source, std::string payload) {
        const auto& destinations = connected_outlets(source);
        std::lock_guard<std::mutex> selection(route_mutex_);
        const auto cursor = next_outlet_[source];
        const auto edge = destinations[cursor % destinations.size()];
        // An attempted turn counts even if write_async fails before it can
        // return a Future (for example, due to allocation failure). Advancing
        // after admission would violate the strict RR contract in that case.
        next_outlet_[source] = (cursor + 1) % destinations.size();
        return write_async(edge, std::move(payload));
    }

    /** Named destination selection is restricted to an existing source edge;
     * a caller cannot use another actor's outbound port by guessing a name. */
    std::shared_future<void> write_to_async(
            const std::string& source, const std::string& target,
            std::string payload) {
        const auto& destinations = connected_outlets(source);
        for (const auto edge : destinations)
            if (schema_[edge].target == target)
                return write_async(edge, std::move(payload));
        throw std::invalid_argument("native actor pipe target is not connected to source");
    }

    /** Stable FNV-1a routing for key affinity across process restarts.
     * Not cryptographic: never use key hashing as authorization. */
    std::shared_future<void> write_by_key_async(
            const std::string& source, const std::string& key,
            std::string payload) {
        const auto& destinations = connected_outlets(source);
        // Retired generations fail before inspecting guest-controlled keys.
        if (closed_.load(std::memory_order_acquire))
            return failed_void("native actor pipe is closed");
        if (key.size() > 4096 || !valid_utf8_key(key))
            throw std::invalid_argument(
                "native actor pipe route key must be bounded canonical UTF-8");
        std::uint64_t digest = UINT64_C(14695981039346656037);
        for (const unsigned char byte : key) {
            digest ^= byte;
            digest *= UINT64_C(1099511628211);
        }
        return write_async(destinations[digest % destinations.size()],
                           std::move(payload));
    }

    void close() noexcept {
        {
            // Serialize terminal publication with ALL admissions, not just
            // per-edge closure. A concurrent close() cannot return before
            // every pending transport Future has been settled.
            std::unique_lock<std::shared_mutex> publication(publication_mutex_);
            if (closed_.exchange(true, std::memory_order_acq_rel)) return;
            for (auto& edge : edges_) {
                std::lock_guard<std::mutex> lock(edge->mutex);
                edge->closed = true;
                // Buffered admitted payloads remain readable after closure.
                for (auto& waiting : edge->writers) {
                    edge->buffered_bytes -= waiting->payload.size();
                    graph_buffered_bytes_.fetch_sub(
                        waiting->payload.size(), std::memory_order_acq_rel);
                    buffered_message_count_.fetch_sub(1, std::memory_order_acq_rel);
                    try { waiting->promise.set_exception(std::make_exception_ptr(
                            std::logic_error("native actor pipe is closed"))); }
                    catch (...) { }
                }
                edge->writers.clear();
                for (auto& waiting : edge->readers) {
                    pending_reader_count_.fetch_sub(1, std::memory_order_acq_rel);
                    try { waiting->set_exception(std::make_exception_ptr(
                            std::logic_error("native actor pipe is closed"))); }
                    catch (...) { }
                }
                edge->readers.clear();
            }
        }
        // Dispatch host-owned STOP callbacks outside the admission barrier:
        // these can re-enter a pipe endpoint and must never deadlock the gate.
        group_->close();
    }

private:
    void initialize(
            NativeSupervisorRegistry& registry,
            const NativeSupervisorRegistry::SupervisorRef& supervisor,
            std::size_t edge_capacity, std::size_t worker_capacity) {
        // Per-payload byte credits do not bound empty/very-small message
        // metadata. Bound configured queue slots before constructing edges:
        // every edge can hold capacity queued messages, pending writers AND
        // pending readers independently. Never allow capacity * edge_count
        // to overflow or reserve an unbounded quantity of host objects.
        static constexpr std::size_t max_edge_slots = 4096;
        static constexpr std::size_t max_graph_edge_slots = 65536;
        static constexpr std::size_t max_workers = 4096;
        if (edge_capacity == 0 || edge_capacity > max_edge_slots)
            throw std::invalid_argument("native pipeline edge slot budget invalid");
        if (worker_capacity == 0 || worker_capacity > max_workers)
            throw std::invalid_argument("native pipeline worker slot budget invalid");
        if (schema_.size() > max_graph_edge_slots / edge_capacity)
            throw std::invalid_argument("native pipeline aggregate edge slot budget exceeded");
        if (max_buffered_bytes_ == 0 || max_buffered_bytes_ > 64 * 1024 * 1024)
            throw std::invalid_argument("native pipeline graph byte budget invalid");
        if (max_buffered_messages_ == 0 || max_buffered_messages_ > 65536)
            throw std::invalid_argument("native pipeline graph message budget invalid");
        if (max_pending_readers_ == 0 || max_pending_readers_ > 65536)
            throw std::invalid_argument("native pipeline pending reader capacity outside 1..65536");
            throw std::invalid_argument("native pipeline graph message budget invalid");
        // Allocate all independently bounded edges before publishing the
        // supervised group. Outbound order is caller-defined graph order.
        edges_.reserve(schema_.size());
        for (std::size_t i = 0; i < schema_.size(); ++i) {
            edges_.push_back(std::make_unique<Edge>(edge_capacity));
            outgoing_[schema_[i].source].push_back(i);
        }
        group_ = registry.create_group(supervisor, worker_capacity);
    }

    const std::vector<std::size_t>& connected_outlets(
            const std::string& source) const {
        const auto it = outgoing_.find(source);
        if (it == outgoing_.end() || it->second.empty())
            throw std::invalid_argument("native actor pipe source has no downstream consumers");
        return it->second;
    }

    static constexpr std::size_t max_payload_bytes = 1024 * 1024;
    // Per-edge resident byte bound, in addition to capacity for queued
    // messages and pending writers. This is not a whole-graph memory quota.
    static constexpr std::size_t max_edge_buffered_bytes = 16 * 1024 * 1024;
    // Lock-free graph reservation; each edge's own mutex already serializes
    // its byte accounting. No lock order inversion with close()/STOP.
    bool reserve_graph_buffered_bytes(std::size_t bytes) noexcept {
        auto current = graph_buffered_bytes_.load(std::memory_order_relaxed);
        do {
            if (current > max_buffered_bytes_ ||
                    bytes > max_buffered_bytes_ - current) return false;
        } while (!graph_buffered_bytes_.compare_exchange_weak(
            current, current + bytes, std::memory_order_acq_rel,
            std::memory_order_relaxed));
        return true;
    }

    /** Bound pending reader promises across the entire graph. */
    bool try_reserve_pending_reader() noexcept {
        auto used = pending_reader_count_.load(std::memory_order_relaxed);
        while (used < max_pending_readers_) {
            if (pending_reader_count_.compare_exchange_weak(
                    used, used + 1, std::memory_order_acq_rel,
                    std::memory_order_relaxed)) return true;
        }
        return false;
    }

    /** The subtraction form avoids unsigned size_t overflow. */
    bool try_reserve_buffered_bytes(std::size_t bytes) noexcept {
        auto used = buffered_payload_bytes_.load(std::memory_order_relaxed);
        while (used <= max_buffered_bytes_
                && bytes <= max_buffered_bytes_ - used) {
            if (buffered_payload_bytes_.compare_exchange_weak(
                    used, used + bytes, std::memory_order_acq_rel,
                    std::memory_order_relaxed))
                return true;
    }

    bool reserve_graph_buffered_messages(std::size_t count) noexcept {
        auto current = buffered_message_count_.load(std::memory_order_relaxed);
        do {
            if (current > max_buffered_messages_ ||
                    count > max_buffered_messages_ - current)
                return false;
        } while (!buffered_message_count_.compare_exchange_weak(
            current, current + count, std::memory_order_acq_rel,
            std::memory_order_relaxed));
        return true;
    }

    bool reserve_graph_buffered_message() noexcept {
        auto current = buffered_message_count_.load(std::memory_order_relaxed);
        while (current < max_buffered_messages_) {
            if (buffered_message_count_.compare_exchange_weak(
                    current, current + 1, std::memory_order_acq_rel,
                    std::memory_order_relaxed)) return true;
        }
        return false;
    }

    /** Reject overlong encodings, surrogate code points, truncated sequences
     * and out-of-range Unicode before hashing. Key byte identity remains
     * caller-defined; normalization (NFC) is an upstream typed-codec duty. */
    static bool valid_utf8_key(const std::string& key) noexcept {
        for (std::size_t i = 0; i < key.size();) {
            const auto lead = static_cast<unsigned char>(key[i]);
            if (lead <= 0x7f) { ++i; continue; }
            std::size_t width = 0;
            if (lead >= 0xc2 && lead <= 0xdf) width = 2;
            else if (lead >= 0xe0 && lead <= 0xef) width = 3;
            else if (lead >= 0xf0 && lead <= 0xf4) width = 4;
            else return false;
            if (width > key.size() - i) return false;
            for (std::size_t j = 1; j < width; ++j) {
                const auto byte = static_cast<unsigned char>(key[i + j]);
                if ((byte & 0xc0) != 0x80) return false;
            }
            const auto second = static_cast<unsigned char>(key[i + 1]);
            if ((lead == 0xe0 && second < 0xa0) ||
                (lead == 0xed && second > 0x9f) ||
                (lead == 0xf0 && second < 0x90) ||
                (lead == 0xf4 && second > 0x8f)) return false;
            i += width;
        }
        return true;
    }

    struct PendingWrite {
        explicit PendingWrite(std::string value) : payload(std::move(value)) {}
        std::string payload;
        std::promise<void> promise;
    };
    struct Edge {
        explicit Edge(std::size_t bound) : capacity(bound) {}
        const std::size_t capacity;
        std::mutex mutex;
        bool closed = false;
        // Protected by mutex; includes queued messages + pending writes.
        std::size_t buffered_bytes = 0;
        std::deque<std::string> messages;
        std::deque<std::shared_ptr<PendingWrite>> writers;
        std::deque<std::shared_ptr<std::promise<std::string>>> readers;
    };

    Edge& at(std::size_t index) {
        if (index >= edges_.size()) throw std::out_of_range("native actor pipe edge");
        return *edges_[index];
    }

    static std::shared_future<void> failed_exception(std::exception_ptr error) {
        std::promise<void> promise;
        promise.set_exception(std::move(error));
        return promise.get_future().share();
    }

    static std::shared_future<void> failed_void(const char* why) {
        std::promise<void> promise;
        promise.set_exception(std::make_exception_ptr(std::logic_error(why)));
        return promise.get_future().share();
    }

    const std::vector<PipeConnection> schema_;
    const std::size_t max_buffered_bytes_;
    const std::size_t max_buffered_messages_;
    const std::size_t max_pending_readers_;
    std::atomic<std::size_t> buffered_message_count_{0};
    std::atomic<std::size_t> pending_reader_count_{0};
    std::vector<std::unique_ptr<Edge>> edges_;
    std::unordered_map<std::string, std::vector<std::size_t>> outgoing_;
    // Held only for deterministic round-robin selection, never on guest
    // execution or across a blocking wait on a Future.
    std::mutex route_mutex_;
    std::unordered_map<std::string, std::size_t> next_outlet_;
    std::shared_ptr<NativeActorGroup> group_;
    // Readers/writers on separate edges run in parallel; only closure gets
    // the exclusive terminal publication barrier. Never held for host STOP.
    std::shared_mutex publication_mutex_;
    std::atomic<bool> closed_{false};
    std::atomic<std::size_t> graph_buffered_bytes_{0};
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS) || defined(ORES_ACTOR_PIPE_TEST_FAULT_INJECTION)
    std::atomic<bool> fail_next_promotion_{false};
    std::atomic<bool> fail_next_enqueue_{false};
    std::atomic<bool> fail_next_pending_allocation_{false};
    std::atomic<bool> fail_next_reader_enqueue_{false};
#ifdef ORES_ACTOR_PIPE_TEST_FAULT_INJECTION
    std::atomic<bool> fail_next_writer_promotion_{false};
    std::atomic<std::size_t> graph_buffered_bytes_{0};
#if defined(ORESLANG_ACTOR_PIPE_FAULT_TESTS)
    std::atomic<bool> fail_next_promotion_{false};
    std::atomic<bool> fail_next_enqueue_{false};
#endif
};

} // namespace oreslang::runtime
