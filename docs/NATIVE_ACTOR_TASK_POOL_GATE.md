# Native actor Task worker-pool gate

Status: **fail-closed precursor; no LLVM guest actor-task execution claim**.

An AttoLang `task { ... }` created inside an actor must execute on the
owning actor incarnation's pool, with every resume serialized through its
actor scheduler and no execution on supervisor CONTROL or a foreign Future
producer. The current native `SourceTaskRuntime` scalar bridge opens its own
single synthetic actor scheduler; that is NOT an actor-owned scheduler.

## Active safeguards

1. `Parser.cpp` rejects `let Task<int> ...` inside the native scalar
   actor `on_message(int)` subset with an actor-scheduler-specific diagnostic.
   It cannot publish an AOT artifact that silently switches to the unrelated
   legacy Task pool.
2. `oreslang_source_task_start_i64_checked` rejects an authenticated actor
   carrier (DATA, WAKE or CONTROL callback) with
   `ORES_SOURCE_TASK_ACTOR_POOL_UNSUPPORTED` before allocating a Task or
   submitting to the synthetic pool. This is a runtime defense in depth for
   hand-written host/FFI call paths.
3. `source_task_i64_runtime_test.c` creates a real native actor callback,
   attempts the legacy Task ABI, verifies explicit rejection, then drains and
   physically retires the actor scheduler.
4. The legacy blocking await rejects the Task's own carrier with
   `ORES_SOURCE_TASK_WOULD_DEADLOCK` and any foreign scheduler carrier with
   `ORES_SOURCE_TASK_CARRIER_WAIT_UNSUPPORTED`. The host regression verifies
   that the latter leaves the result available to an external caller.
5. Legacy Task runtime shutdown rejects every scheduler carrier before taking
   the runtime mutex, even after the foreign Task is consumed. Only an external
   host may perform the final physical drain and reclaim.

The eight unchanged native C and header/test blobs have an executed
GCC O2, Clang O2, and GCC ASan/UBSan **host-only** proof on the private CI
carrier run #43312320747 (2026-11-12). That receipt predates the additional
native parser fixture; it is not an exact-HEAD LLVM parser or compiler proof.

## Compiler-negative gate

Hosted targets compile `tests/fixtures/source-actor-task-await-staged.atto`.
A target with no worker pool (wasm32) must refuse it without printing IR. The existing
`scripts/test-source-task-atto-aot.sh` exact-source O0/O2 gate checks the
expected precise diagnostic alongside other native Task negative cases.

## Required before enabling source actor Tasks

- Replace single synthetic `Task<int>` ownership with a per-actor
  incarnation task record and authenticated scheduler admission.
- Add bounded actor-owned continuation slots (including STOP cleanup lane).
- Implement async suspend/resume without parking an actor carrier and route
  external Future completion through scheduler wake admission only.
- Check mandatory producer dependencies in the same admission that owns
  the pending WAKE ticket. Qualify mixed wait cycles and nonparking contention
  with the [cooperative deadlock contract](https://github.com/atto-lang/atto-spec/blob/main/language/cooperative-deadlock-detection-v1.md) and its [conformance cases](https://github.com/atto-lang/atto-platform-conformance/blob/main/contracts/cooperative-deadlock-v1.json).
- Transfer immutable/owned captures with checked Send authority and enforce
  private/untrusted quotas through nested tasks.
- Seal admission with actor STOP; prove cancellation, cleanup and physical
  retirement before `get_done()`.
- Execute the same `.atto` guest conformance fixtures as the Java backend
  with compiler digests, exact head/tree SHAs, real worker-pool receipts,
  concurrency stress and sanitizer evidence.

The host-only refusal is a safety property, **not functional parity**.
