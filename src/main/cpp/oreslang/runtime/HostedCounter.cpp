// Trusted host ABI. The compiler only emits handles from the pinned std unit.
// Each root owns its cells and awaits every task before releasing them.
#include "HostedCounter.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>
#include <type_traits>

struct atto::hosted::CounterTask {
    void (*run)(void*);
    void* capture;
    CounterTask* next = nullptr;
    bool done = false;
    std::condition_variable finished;
};

namespace {
using namespace atto::hosted;
thread_local std::size_t worker_slot = 0;

[[noreturn]] void fail(const char* message) {
    std::fprintf(stderr, "Atto counter: %s\n", message);
    std::fflush(stderr);
    std::_Exit(1);
}

template <class Counter> void resize(Counter* counter, std::int64_t width) {
    if (width < 1 || width > 4096) fail("invalid counter parallelism");
    if (!counter->set_parallelism(width)) fail("allocation failed");
}

template <class Counter> Counter* create(std::int64_t width) {
    auto* counter = new (std::nothrow) Counter;
    if (!counter) fail("allocation failed");
    resize(counter, width);
    return counter;
}

template <class Counter> auto sample(Counter* counter, std::int64_t index) {
    if (index < 0 || index >= 4096) fail("shard index out of bounds");
    auto result = counter->load_shard(static_cast<std::size_t>(index));
    if (!result) fail("shard index out of bounds");
    return *result;
}

constexpr unsigned max_workers = 32;
unsigned initial_workers() {
    if (const char* value = std::getenv("ATTO_COUNTER_WORKERS")) {
        unsigned count = 0;
        const char* end = value + std::strlen(value);
        auto parsed = std::from_chars(value, end, count);
        if (parsed.ec != std::errc{} || parsed.ptr != end || count < 1 || count > max_workers)
            fail("invalid ATTO_COUNTER_WORKERS");
        return count;
    }
    return std::clamp(std::thread::hardware_concurrency(), 1u, max_workers);
}

// One process-wide pool for this bounded hosted profile. Only the root can
// submit or await. Each worker drains its FIFO even after its slot retires.
// No pool lock is held while executing guest code, including adds and reads.
class Pool {
    struct Worker {
        std::thread thread;
        std::condition_variable ready;
        CounterTask* head = nullptr;
        CounterTask* tail = nullptr;
    };

    std::mutex mutex_;
    std::array<Worker, max_workers> workers_;
    unsigned active_ = initial_workers();
    bool stopping_ = false;
    // The compiler admits at most 32 counter bindings per root. Membership
    // changes are serialized with pool resize. Detach before fixing a width
    // or freeing storage, so the pool can no longer reach the counter.
    std::array<IntCounter*, 32> integers_{};
    std::array<FloatCounter*, 32> floats_{};

    template<class Counter> auto& automatic() {
        if constexpr (std::is_same_v<Counter, IntCounter>) return integers_;
        else return floats_;
    }

    void serve(unsigned index) {
        worker_slot = index + 1;
        auto& worker = workers_[index];
        std::unique_lock lock(mutex_);
        for (;;) {
            worker.ready.wait(lock, [&] { return worker.head || stopping_; });
            if (!worker.head) return;
            auto* task = worker.head;
            worker.head = task->next;
            if (!worker.head) worker.tail = nullptr;
            lock.unlock();
            task->run(task->capture);
            lock.lock();
            task->done = true;
            // Wake under the lock so join cannot free the condition variable
            // before this notification completes.
            task->finished.notify_one();
        }
    }

public:
    ~Pool() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        for (auto& worker : workers_) worker.ready.notify_one();
        for (auto& worker : workers_) if (worker.thread.joinable()) worker.thread.join();
    }

    CounterTask* submit(void (*run)(void*), void* capture, unsigned ordinal) {
        std::lock_guard lock(mutex_);
        const auto index = (ordinal - 1) % active_;
        auto& worker = workers_[index];
        if (!worker.thread.joinable())
            worker.thread = std::thread([this, index] { serve(index); });
        auto* task = new CounterTask{run, capture, nullptr, false, {}};
        if (worker.tail) worker.tail->next = task;
        else worker.head = task;
        worker.tail = task;
        worker.ready.notify_one();
        return task;
    }

    void join(CounterTask* task) {
        std::unique_lock lock(mutex_);
        task->finished.wait(lock, [&] { return task->done; });
        delete task;
    }

    template<class Counter> Counter* follow() {
        std::lock_guard lock(mutex_);
        for (auto& entry : automatic<Counter>()) {
            if (!entry) {
                entry = create<Counter>(active_ + 1);
                return entry;
            }
        }
        fail("automatic counter limit exceeded");
    }

    template<class Counter> void detach(Counter* counter) {
        std::lock_guard lock(mutex_);
        for (auto& entry : automatic<Counter>()) {
            if (entry == counter) {
                entry = nullptr;
                break;
            }
        }
    }

    bool set_workers(std::int64_t count) {
        if (count < 1 || count > max_workers) return false;
        std::lock_guard lock(mutex_);
        if (active_ == count) return true;
        for (auto* counter : integers_) if (counter) resize(counter, count + 1);
        for (auto* counter : floats_) if (counter) resize(counter, count + 1);
        active_ = static_cast<unsigned>(count);
        return true;
    }
};

Pool& pool() {
    static Pool instance;
    return instance;
}
} // namespace

extern "C" {
[[noreturn]] void atto_counter_invalid_width() {
    fail("invalid counter parallelism");
}
IntCounter* atto_counter_new_i64(std::int64_t width) {
    return create<IntCounter>(width);
}
FloatCounter* atto_counter_new_f64(std::int64_t width) {
    return create<FloatCounter>(width);
}
IntCounter* atto_counter_automatic_i64() {
    return pool().follow<IntCounter>();
}
FloatCounter* atto_counter_automatic_f64() {
    return pool().follow<FloatCounter>();
}
void atto_counter_drop_i64(IntCounter* counter) {
    pool().detach(counter);
    delete counter;
}
void atto_counter_drop_f64(FloatCounter* counter) {
    pool().detach(counter);
    delete counter;
}

void atto_counter_add_i64(IntCounter* counter, std::int64_t delta) {
    counter->add(worker_slot, delta);
}
void atto_counter_add_f64(FloatCounter* counter, double delta) {
    counter->add(worker_slot, delta);
}
std::int64_t atto_counter_retained_shards_i64(IntCounter* counter) {
    return counter->retained_shards();
}
std::int64_t atto_counter_retained_shards_f64(FloatCounter* counter) {
    return counter->retained_shards();
}
std::int64_t atto_counter_load_shard_i64(IntCounter* counter, std::int64_t i) {
    return sample(counter, i);
}
double atto_counter_load_shard_f64(FloatCounter* counter, std::int64_t i) {
    return sample(counter, i);
}
void atto_counter_set_parallelism_i64(IntCounter* counter, std::int64_t width) {
    pool().detach(counter);
    resize(counter, width);
}
void atto_counter_set_parallelism_f64(FloatCounter* counter, std::int64_t width) {
    pool().detach(counter);
    resize(counter, width);
}

bool atto_counter_set_worker_count(std::int64_t count) {
    return pool().set_workers(count);
}
CounterTask* atto_counter_spawn(void (*run)(void*), void* capture, std::int64_t ordinal) {
    if (!run || !capture || ordinal < 1 || ordinal > max_workers || worker_slot)
        fail("invalid task binding");
    try {
        return pool().submit(run, capture, static_cast<unsigned>(ordinal));
    } catch (...) {
        fail("CPU task admission failed");
    }
}
void atto_counter_join(CounterTask* task) {
    if (!task || worker_slot) fail("invalid task join");
    try {
        pool().join(task);
    } catch (...) {
        fail("CPU task join failed");
    }
}

void atto_counter_write_u64(std::uint64_t value) {
    if (std::printf("%" PRIu64, value) < 0) fail("stdout failure");
}
void atto_counter_write_i64(std::int64_t value) {
    if (std::printf("%" PRId64, value) < 0) fail("stdout failure");
}
void atto_counter_write_text(const char* text) {
    if (std::fputs(text, stdout) < 0) fail("stdout failure");
}
void atto_counter_write_f64(double value) {
    char buf[64];
    auto result = std::to_chars(buf, buf + sizeof(buf) - 1, value);
    if (result.ec != std::errc{}) fail("invalid floating output");
    *result.ptr = '\0';
    atto_counter_write_text(buf);
    // Preserve the floating type of integral samples in the guest output.
    if (std::isfinite(value) && std::strpbrk(buf, ".eE") == nullptr) atto_counter_write_text(".0");
}
} // extern "C"
