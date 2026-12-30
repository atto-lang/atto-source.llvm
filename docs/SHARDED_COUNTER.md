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
cmake --build build --target oreslang-llvmc atto_hosted_counter
build/oreslang-llvmc tests/sharded-counter/tasks.atto > build/tasks.ll
clang++ -O2 build/tasks.ll build/libatto_hosted_counter.a -pthread -o build/tasks
build/tasks
ctest --test-dir build -R '^native_sharded_counter_guest$' --output-on-failure
```

The example fixture prints `0|8042|3.75`. The CTest compiles and runs the
shared positive cases at two optimization levels and checks rejection before
IR, runtime bounds failures and worker routing. The slot test writes distinct
amounts on the root and two workers. After shrinking to one active shard the
three cell values are 3, 7 and 11, the total is 21 and the retained extent is 4.

## Limits and semantics

* This initial profile supports one public void main, immutable counter
  bindings, scalar locals, checked addition, comparisons, simple conditionals,
  zero-based counted loops, stdout writes and structured CPU tasks. It accepts
  up to 32 counters and 32 tasks per program. Unsupported declarations,
  captures, imports or target profiles fail before code generation.
* Each CPU task runs on a dedicated host thread and captures one immutable
  counter handle. The compiler requires exactly one top-level await per task.
  The main thread releases all owned counters on normal return after joining
  the workers. Actors, tenant isolation, arbitrary object transfer, strict
  AOT certification and freestanding targets are outside this profile.
* The root uses slot zero. Worker slots start at one and are reduced modulo
  the active width. The automatic width samples host hardware concurrency at
  construction, clamped to 1 through 33. Use `resize_int` or `resize_float`
  for later changes. This backend does not yet follow a live carrier pool.
* Each counter reserves 4096 padded cells, about 512 KiB, up front. Tasks and
  counters allocate at creation. An add or resize needs no new cells. A read
  sums the largest width ever exposed, including inactive cells. Concurrent
  reads may combine values from different instants. Join the writers for a
  final count. Floating-point rounding depends on update order.
* Integer additions wrap modulo 2⁶⁴. Use `add_u64` for unsigned high and low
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

The probe compiles Atto programs with one active shard and with one active
shard per worker. Both use the same counter and checked loop. Each worker adds
one two million times. The harness alternates ordering, warms up once, verifies
every final total and reports the median of five full process runs per case.
Timings include thread startup, the final reduction and process teardown.
The one-shard control still pays the counter's routing cost.
