#pragma once

#include "atto/sharded_counter_v1.hpp"
#include <cstdint>

namespace atto::hosted {
using IntCounter = sharded_counter_v1::Counter<std::int64_t, 4096>;
using FloatCounter = sharded_counter_v1::Counter<double, 4096>;
struct CounterTask;
} // namespace atto::hosted

extern "C" {
// Trusted host control. Guest code can resize individual counters only.
bool atto_counter_set_worker_count(std::int64_t count);
atto::hosted::CounterTask* atto_counter_spawn(void (*run)(void*), void* capture,
                                            std::int64_t ordinal);
void atto_counter_join(atto::hosted::CounterTask* task);

atto::hosted::IntCounter* atto_counter_new_i64(std::int64_t width);
atto::hosted::FloatCounter* atto_counter_new_f64(std::int64_t width);
atto::hosted::IntCounter* atto_counter_automatic_i64();
atto::hosted::FloatCounter* atto_counter_automatic_f64();
void atto_counter_drop_i64(atto::hosted::IntCounter*);
void atto_counter_drop_f64(atto::hosted::FloatCounter*);
void atto_counter_add_i64(atto::hosted::IntCounter*, std::int64_t);
void atto_counter_add_f64(atto::hosted::FloatCounter*, double);
std::int64_t atto_counter_retained_shards_i64(atto::hosted::IntCounter*);
std::int64_t atto_counter_retained_shards_f64(atto::hosted::FloatCounter*);
std::int64_t atto_counter_load_shard_i64(atto::hosted::IntCounter*, std::int64_t);
double atto_counter_load_shard_f64(atto::hosted::FloatCounter*, std::int64_t);
void atto_counter_set_parallelism_i64(atto::hosted::IntCounter*, std::int64_t);
void atto_counter_set_parallelism_f64(atto::hosted::FloatCounter*, std::int64_t);
}
