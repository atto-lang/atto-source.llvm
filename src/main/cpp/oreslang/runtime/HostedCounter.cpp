// Trusted host ABI. The compiler only emits handles from the pinned std unit.
// Each root owns its cells and joins every worker before releasing them.
#include "atto/sharded_counter_v1.hpp"
#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <new>
#include <thread>

namespace {
using IntCounter = atto::sharded_counter_v1::Counter<std::int64_t, 4096>;
using FloatCounter = atto::sharded_counter_v1::Counter<double, 4096>;
thread_local std::size_t worker_slot = 0;

[[noreturn]] void fail(const char* message) {
    std::fprintf(stderr, "Atto counter: %s\n", message);
    std::fflush(stderr);
    std::_Exit(1);
}

template <class Counter> Counter* create(std::int64_t width) {
    auto* counter = new (std::nothrow) Counter;
    if (!counter) fail("allocation failed");
    if (!counter->set_parallelism(width)) fail("invalid counter parallelism");
    return counter;
}

template <class Counter> auto sample(Counter* counter, std::int64_t index) {
    if (index < 0 || index >= 4096) fail("shard index out of bounds");
    auto result = counter->load_shard(static_cast<std::size_t>(index));
    if (!result) fail("shard index out of bounds");
    return *result;
}

unsigned default_width() {
    // Root plus at most 32 CPU task slots in the bounded hosted profile.
    return std::clamp(std::thread::hardware_concurrency(), 1u, 33u);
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
    return create<IntCounter>(default_width());
}
FloatCounter* atto_counter_automatic_f64() {
    return create<FloatCounter>(default_width());
}
void atto_counter_drop_i64(IntCounter* counter) {
    delete counter;
}
void atto_counter_drop_f64(FloatCounter* counter) {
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
    if (!counter->set_parallelism(width)) atto_counter_invalid_width();
}
void atto_counter_set_parallelism_f64(FloatCounter* counter, std::int64_t width) {
    if (!counter->set_parallelism(width)) atto_counter_invalid_width();
}

std::thread* atto_counter_spawn(void (*run)(void*), void* capture, std::int64_t slot) {
    if (!run || !capture || slot < 1 || slot > 32) fail("invalid task binding");
    try {
        return new std::thread([=] {
            worker_slot = static_cast<std::size_t>(slot);
            run(capture);
        });
    } catch (...) {
        fail("CPU task admission failed");
    }
}
void atto_counter_join(std::thread* worker) {
    try {
        worker->join();
        delete worker;
    } catch (...) {
        fail("CPU task join failed");
    }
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
