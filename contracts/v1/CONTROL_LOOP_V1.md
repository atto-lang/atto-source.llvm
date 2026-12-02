# Control loop contract v1

The runtime main loop shared by every `atto-source.*` backend. Each backend
implements it in its own code and language. This document fixes the
observable behaviour and the safety invariants, not the data structures.
Companion: `TIMER_ENGINE_V1.md` (the timer engine and its conformance vector).

## Backend roles

| Mode | Backends | Who owns the loop |
|---|---|---|
| `run()`: native/AOT, runtime-owned | atto-source.java (JVM, GraalVM Native Image), atto-source.llvm, atto-source.forge, atto-source.cranelift, atto-source.net (NativeAOT) | the runtime: its own carriers, poller and timers |
| `tick(budget)`: embedded, host-driven | atto-source.rs (Wasm in browser and Node.js), atto-lang.github.io | the host event loop (worker or libuv); the runtime runs bounded turns |

Both modes drive the same scheduling state machine. The browser/Node loop is
a client of this contract, not a model for it.

Constraints for `run()` backends:

- Full AOT: no interpreter or JIT is needed to execute guest code.
- Zero guest GC: guest data lives in 32-bit-offset actor heaps and arenas,
  reclaimed deterministically through ownership and borrow checking.
- No managed or heap allocation on the loop's hot path after warm-up.

## Phases

Every backend implements these logical responsibilities. They describe what
must happen, not a required physical order.

1. **CONTROL**: supervision, STOP, retire, cancellation.
2. **WAKE**: authenticated resumptions: explicit `publish_wake` and I/O readiness.
3. **TIMERS**: expired deadlines (TIMER_ENGINE_V1).
4. **DATA**: mailbox admission and dispatch.
5. **EXECUTION**: bounded actor and task turns. A turn yields at its budget
   (`rt cooperate` checkpoints).
6. **RECLAMATION**: actor heaps, frames and loans freed only after
   quiescence.
7. **PARK** (`run()`) / **RETURN** (`tick()`): block until I/O readiness, the
   next deadline, or a signal (`run()`), or return `{has_ready_work,
   next_deadline}` to the host (`tick()`).

## Resumption: wake tickets

A suspended continuation resumes only through a scheduler-issued wake
ticket, authenticated by producer and target incarnation, continuation
slot/generation, code generation and descriptor generation.
`reserve → transfer → publish(READY | CANCELLED | FAILED)`. Exactly one
terminal outcome per ticket, delivered on the producer's own actor lane, never
inline on a completion, timer or reactor thread.

A TRANSFERRED ticket can be resumed by up to three sources. The first to fire
disarms the others, under the scheduler lock:

| Source | Arm | Cancel (wins only if first) | Outcome |
|---|---|---|---|
| explicit completion | (producer thread) | `abort_transferred_wake` | `publish_wake(outcome)` |
| deadline | `arm_wake_timer(ticket, delay)` | `cancel_wake_timer` → CANCELLED | READY, I/O mask 0 |
| readiness | `arm_wake_io(ticket, fd, events)` | `cancel_wake_io` → CANCELLED | READY, I/O mask = delivered events |
| scalar channel operation | `arm_channel_read` / `arm_channel_write` with a RESERVED self-ticket | `cancel_channel_wait` → CANCELLED | READ, WRITTEN or EOF on READY, CLOSED on FAILED |

Arming both a deadline and readiness on one ticket gives read-with-deadline:
the continuation checks `current_wake_io_events()` (0 means the deadline won).

The native scalar channel path binds a fixed set of channel slots to one
scheduler domain at startup. It commits either a rendezvous or a bounded
FIFO buffer operation under the scheduler lock. A pending operation uses the
existing wake credit and relinquishes its carrier. A deadline can compete
with the channel. Kernel readiness uses a separate ticket. A failed arm
leaves reservation ownership with the caller. A committed result is visible
only on the authenticated WAKE dispatch for that ticket. Close drains
buffered values before EOF and fails pending writes. STOP unlinks waits
without executing guest code. Compiler lowering still needs to bind
source-level channel handles and actor frames to this runtime surface.

## `run()` loop invariants

- **No busy-wait.** An idle carrier parks. The bounded bootstrap spin is the
  only exception.
- **One keeper.** At most one idle carrier blocks in the poller (epoll, kqueue,
  IOCP, NIO Selector), with timeout = next timer deadline. Other idle carriers
  park untimed. Only the nearest deadline is armed with the host.
- **No lost wakeups.** The keeper publishes "parked" under the scheduler lock
  before blocking. Every signal (new work for a keeper-only idle pool, an
  earlier deadline, retire) goes through a level-triggered or sticky wake
  source (eventfd, `EVFILT_USER`, Selector wakeup) that stays pending until
  drained.
- **No starvation under load.** While timers or watches are pending, every
  dispatch iteration polls due timers, and busy carriers poll readiness
  nonblocking at a bounded rate (native: at most every 250 µs).
- **Reactor never runs guest code.** It only publishes wakes.
- **Bounded draining.** Expired timers and ready events are processed in
  bounded batches.
- **STOP wins.** STOP or retire releases timer, I/O and channel wake loans
  immediately without running guest code, unlinking the associated wait
  or deregistering its descriptor.
  Generation fencing makes stale events inert.
- **No per-operation allocation.** Timer and watch tables are preallocated
  with fixed capacity, and handles are `(generation << 32) | (index + 1)`.

## Status by backend (2026-11-29)

### LLVM hosted source continuations

Standalone continuation guests accept `--scheduler-mode=auto|round-robin|work-stealing`
or IDs `0`, `2`, and `3`. `--carriers=1..10` sets the worker ceiling, and
`--single-threaded` drives the loop on the caller without starting a worker.
Duplicate policy flags, unsupported policies and conflicting worker limits
fail before guest admission.

In work-stealing mode each actor lane has a stable home queue per eligible
turn class. An idle worker can claim from another home in its scheduler domain.
When both homes have work, a worker checks peers after at most four local
claims per class. CONTROL and cleanup use shared FIFO queues, and the
scheduler's physical execution claim continues to guard every turn. Ready
links and worker queues are allocated at startup. `--report-waits` reports
the worker ceiling, started workers and successful steals in mode 3.
Native VM hosts can set the policy of each cold domain independently.
Peer selection reads only the ready queues of that domain.

The compiled scalar actor receiver supports a capture-free child task with
typed literal timer waits and `rt cooperate` before the result. The retained
receive keeps its actor-owned logical frame while the worker is released.
A later TASK, WAKE or cleanup turn authenticates that exact receive before
claiming the parked frame. STOP cancels the child's outstanding timer and
scrubs the frame before physical retirement.

| Backend | Scheduler | TIMERS | WAKE (I/O) | PARK |
|---|---|---|---|---|
| llvm | NativeActorScheduler (C11, multi-carrier) | in-scheduler wheel (#1149/#1167) | in-scheduler epoll/kqueue watches (this PR) | keeper in poller, timeout = next deadline (this PR) |
| java | OresScheduler (JVM) | OresTimerWheel + one MonotonicTimerDriver thread (#2096) | NioReadinessGroup / SharedReactorPool | to do: carrier-integrated Selector keeper |
| forge | none yet (SharedReactorPool shell) | to do | to do | to do |
| cranelift | none yet | to do | to do | to do |
| net | none yet (SharedReactorPool shell) | to do | to do | to do |
| rs (tick) | Wasm host-driven | host timers | host events | RETURN to host |

## Conformance (to build)

- **L0 timer vector:** shared checksum, passing in java and llvm (TIMER_ENGINE_V1).
- **L0 loop scenarios:** each `run()` backend must pass the same host-level
  matrix:
  - a parked keeper woken by readiness
  - read-with-deadline, both outcomes
  - cancel vs readiness, and cancel vs expiry, in both orders
  - STOP releasing armed loans
  - a busy carrier still delivering readiness and expiry
  - N concurrent watches and timers
  - retire with pending loans

  llvm: `native_actor_scheduler_io_park` and `native_actor_scheduler_timers_phase`.
- **L1+:** compiled `.atto` guests (`sleep`, socket read with timeout, actor
  servers) exercising the same paths through AOT-lowered continuations. Not
  yet done on any backend.
