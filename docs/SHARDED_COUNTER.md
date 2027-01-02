# Sharded counters in hosted LLVM programs

The hosted compiler accepts a bounded set of programs importing
`atto.std/sharded_counter` and optionally `atto.core/counter_math`. Both units
come from the [shared library](https://github.com/atto-lang/atto-common-source/pull/560)
at the revision recorded in `vendor/atto-stdlib/lock.json`. The native loader
resolves their compiler-owned identities and the emitter compiles the Atto
functions, including the integer and floating reduction loops. Native bindings
supply padded atomic cells, worker slots, joins and stdout.

```atto
import module sharded_counter as c from "atto.std/sharded_counter";
pub async fnc main(): void {
  val count = c.automatic_int();
  val Future<void> worker = cpu task {
    c.add_int(count, 42);
    return;
  };
  await worker;
  stdio.stdout.write(c.value_int(count));
  return;
}
```

## Compile and run

Use a hosted Unix build with LLVM, a matching Clang++, a C++20 standard
library and Rust for the test harness. With the compiler configured in
`build` and testing enabled, run the following from the repository root.

```sh
cmake --build build --target oreslang-llvmc atto_counter_pool_test
build/oreslang-llvmc tests/sharded-counter/tasks.atto > build/tasks.ll
clang++ -O2 build/tasks.ll build/libatto_hosted_counter.a -pthread -o build/tasks
build/tasks
ctest --test-dir build -R '^(native_sharded_counter_guest|hosted_counter_pool)$' --output-on-failure
```

The example fixture prints `0|8042|3.75`. The CTest compiles and runs the
shared positive cases at two optimization levels and checks rejection before
IR, runtime bounds failures and worker routing. The slot test writes distinct
amounts on the root and two workers. After shrinking to one active shard the
three cell values are 3, 7 and 11, the total is 21 and the retained extent is 4.
With one worker the same two tasks share slot one and produce 3, 18 and 0.
The host test checks thread reuse, queued work on a retiring worker, explicit
width overrides and exact totals after 2,000 changes to pool size.

## Worker selection

The hosted counter profile has one process-wide pool. Set
`ATTO_COUNTER_WORKERS` to a decimal integer from 1 through 32 before launching
the program. By default the pool uses hardware concurrency clamped to that
range. Threads start on first use. CPU tasks are assigned round-robin by
submission order. A thread keeps its slot across tasks. The root uses slot
zero and workers use slots 1 through the configured count.

Automatic counters follow the configured worker count plus one for the root.
A trusted embedding host can change the count with
`atto_counter_set_worker_count` in [HostedCounter.hpp](../src/main/cpp/oreslang/runtime/HostedCounter.hpp).
An invalid count returns false. Shrinking redirects future submissions.
Retired workers finish queued work and park until reused or the process exits.
An add selects the worker slot modulo the current width. A successful explicit
`resize_int` or `resize_float` fixes that counter's width independently of later
pool changes. The pool mutex protects scheduling and automatic registration.
Adds and reads take no pool lock.

## Limits and semantics

* This initial profile supports one public void main, immutable counter
  bindings, scalar locals, checked addition, comparisons, simple conditionals,
  zero-based counted loops, stdout writes and structured CPU tasks. It accepts
  up to 32 counters and 32 tasks per program. Unsupported declarations,
  captures, imports or target profiles fail before code generation.
* Each CPU task runs on a reusable worker and captures one immutable
  counter handle. The compiler requires exactly one top-level await per task.
  The main thread releases all owned counters on normal return after joining
  the tasks. Actors, tenant isolation, arbitrary object transfer, strict
  AOT certification and freestanding targets are outside this profile.
* A counter starts with one inline cell and allocates padded segments on
  growth up to 4096 cells. Existing cells stay in place through shrink and
  regrowth. Allocation failure terminates the standalone program. A read
  sums the largest width ever exposed, including inactive cells. Concurrent
  reads may combine values from different instants. Join the writers for a
  final count. Floating-point rounding depends on update order.
* Integer additions wrap modulo 2⁶⁴. Use `new_u64(width)` or `automatic_u64()`
  for a `ShardedCounter<u64>`. Add with `counter.add(1u64)` and read with
  `value_u64(counter)`. Signed handles retain `add_u64` for high and low
  32-bit halves. Decode both halves from one `value_int` sample using
  `counter_math.u64_high` and `counter_math.u64_low`.
* The standalone process reports invalid dynamic constructor widths and
  invalid shard indices on stderr and exits with status 1. A literal invalid
  constructor width is rejected at compile time. An invalid shared resize
  returns false and leaves the layout unchanged.

## Measure write contention

```sh
rustc --edition 2021 -O benchmarks/sharded_counter.rs -o build/counter-bench
build/counter-bench build/oreslang-llvmc clang++ build/libatto_hosted_counter.a
```

The probe compiles Atto programs with one active shard, a fixed shard per
worker, and automatic routing. All three use the same checked loop and the
same pool size. Each worker adds one two million times. The harness rotates
ordering, warms up once, verifies every final total and reports the median
of five full process runs per case.
Timings include thread startup, the final reduction and process teardown.
The one-shard control still pays the counter's routing cost.

For direct host controls, use the Release runtime archive and run the
separate C++20 probe from the repository root.

```sh
clang++ -std=c++20 -O3 -Inative/include -Isrc/main/cpp benchmarks/hosted_counter.cpp \
  build/libatto_hosted_counter.a -pthread -o build/host-counter-bench
build/host-counter-bench
```

The host probe starts each timer with all workers ready, releases them
together and stops after joining the last task. It checks the total outside
the timed region. Each worker makes 250,000 increments. It uses the same
pool for a relaxed atomic, a mutex, a mutex plus Left-Right publication, and
the automatic counter through the host ABI. Each case has one warm-up and
five measured trials with rotating order. Compare columns within a probe.

Left-Right favors frequent consistent reads. Its implementation publishes a
replacement value, so this probe serializes writers and finishes replica
repair on every increment, with one reader slot and no concurrent readers.
The sharded counter instead allows independent updates and pays for a scan
on read. This write-only workload measures the cost of those choices. It
does not compare read latency or provide equivalent snapshot guarantees.

### Mixed reads and increments

Build the standalone native probe with an optimizing C++20 compiler.
It uses the same padded storage as the runtime and the existing
`LeftRightSnapshotV1` implementation. It does not call the compiler or
include guest ABI costs.

```sh
clang++ -std=c++20 -O3 -Inative/include -Isrc/main/cpp \
  benchmarks/counter_mix.cpp -pthread -o build/counter-mix
build/counter-mix > build/counter-mix.csv
```

The probe reports median **millions of total operations per second** at
each read percentage. Four or eight threads each perform 500,000 operations.
Every thread repeats a shuffled schedule of 10,000 operations with exactly
the chosen fraction of reads. The seed depends on the slot so each strategy
sees the same workload. Thread creation and shuffle precede the timer.
Each case has one warm-up followed by five runs with rotating order.

* The plain counter uses relaxed atomic loads and increments.
* The sharded counter uses one active shard per thread. Each read visits
  every retained shard.
* Left-Right uses a distinct reader ticket per thread. Writers serialize
  full replacement and finish replica repair before the next increment.

The probe checks monotone observations and bounds for this increment-only
workload and verifies the exact sum after joining. Its reads cannot establish
a consistent snapshot for the sharded version. A read percentage where two
curves cross depends on cache topology, scheduling and workload. Repeat the
probe on the deployment hardware before choosing a strategy.
