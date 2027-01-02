# Freestanding actor kernel prototype (Cortex-M)

This slice advances [issue #612](https://github.com/ores-truffle-oreslang/oreslang-source.llvm/issues/612) without redefining the hosted actor runtime.

## Current contract

- `FreestandingActorKernel.c/.h` use only `<stdint.h>`. The caller supplies **zero-initialized** `OresKernel` storage. There are no allocator, libc, pthread, syscall, POSIX, GC, or native runtime dependencies.
- A **single trusted cooperative executor** drives one event per `ores_kernel_tick`. It is not concurrent, interrupt-safe, or currently preemptive. No anonymous worker threads are created.
- At most **8 actor slots**, **16 pending i64 messages per slot**, and **4 actor-local u64 fields**. These are prototype capacity constants, not yet profile-dependent budgets.
- Per-slot monotonic generations **and a local owner pointer** reject stale and cross-kernel refs for send/stop/snapshot, including two kernels with the same slot and generation. Generation wrap permanently exhausts a slot. Reinitializing CONTROL advances generations; reset while a turn executes is rejected. The owner pointer is a process-local C identity check, **not an unforgeable permission token, guest ActorRef, or cross-process wire encoding**.
- Calls to spawn/send/stop/snapshot from a running handler are rejected. Actor handlers cannot asynchronously await or call actor-graph operations yet.
- Stop prevents new messages but drains admitted ones before retirement; double-stop and stale references fail closed. On handler failure or corrupt queue metadata (out-of-bounds head, length, invalid handler or closing state), that actor's mailbox and private fields are cleared, the slot is retired, and a fault counter is incremented with saturation. The processed counter also saturates instead of wrapping.
- Retirement uses volatile scalar writes for actor-owned fields and mailbox payloads, retaining explicit zeroization under optimizations. This does **not** prove that stale CPU registers, cached copies, DMA, arbitrary C aliases or external hardware buffers were scrubbed.
- Snapshot only exports processed count and last scalar result. The callback field pointer is not exported by the API, but isolation is **logical**, not MPU-enforced: a native C handler can still form or retain raw pointers. This is not yet an adversarial untrusted actor sandbox.

## Run narrow host and ARM checks

```sh
cc -std=c11 -Wall -Wextra -Werror -pedantic -fsanitize=address,undefined \
  -fno-sanitize-recover=all -Isrc/main/cpp \
  src/main/cpp/oreslang/runtime/FreestandingActorKernel.c \
  tests/freestanding_actor_kernel_test.c -o /tmp/ores-freestanding && /tmp/ores-freestanding

clang --target=thumbv7m-none-eabi -mcpu=cortex-m3 -mthumb \
  -std=c11 -ffreestanding -fno-builtin -Wall -Wextra -Werror -pedantic -Os \
  -Isrc/main/cpp -c src/main/cpp/oreslang/runtime/FreestandingActorKernel.c \
  -o /tmp/ores-freestanding-arm.o
readelf -Ws /tmp/ores-freestanding-arm.o
```

The checked-in CMake targets `freestanding_actor_kernel_bounded_host` and `freestanding_actor_kernel_model_100k` are host-only and force assertions on even in Release builds. The first exercises actor-private state, round-robin mailboxes, capacity, stop/drain, stale/foreign refs, reset, malformed queue metadata, counter saturation, handler faults, and reentrancy. The second compares 100,000 deterministically generated actor operations with an independent bounded-mailbox model, including stale refs and full post-operation state invariants. The ARM object was independently checked to contain **no named undefined symbols**, but an object is not a bootable image.

## Compiled actors on Cortex-M

`oreslang-llvmc --target=thumbv7m-none-eabi` output links with
`FreestandingActorKernel.c` and `FreestandingSourceActor.c`, without libc. The
adapter implements the runtime calls the compiler emits today: checked actor IDs,
status-returning field access and one int parameter frame per turn. A denied
access or a checked guest failure stops the machine, because no supervisor exists
here to restart the actor. `tests/freestanding_source_actor_compiler_qemu.py`
builds two `.atto` actors and runs them on an emulated Cortex-M3.

## What is deliberately NOT proven

1. The hosted `SourceActorBootstrap.c` still uses `pthread`, `calloc` and `free`; it says nothing about freestanding parity.
2. Compiled actors are tested only with `int` messages, `int` fields and actors spawned and stopped by `main`. Class or task fields, suspension and actors that spawn actors are not covered.
3. The linker checks the Cortex-M memory map and reserves 4 KiB of stack, but detailed worst-case stack/RAM accounting, arena provenance, MPU enforcement, hard real-time guarantees, class fields, actor groups, supervisor restart, and hot reload remain unverified.

## Required follow-up

Establish provenance-enforced actor state, MPU and interrupt constraints, and explicit worst-case RAM and stack budgets.

## Standalone Cortex-M C-kernel firmware integration evidence (2026-10-18)

The repository now includes `tests/freestanding_actor_kernel_firmware.c`.
It exercises **two C-handled actor instances**, mailbox FIFO and overflow,
CONTROL stop/drain, read-only state inspection, foreign/stale references,
a handler failure, and damaged mailbox metadata. A deliberately failing
`NEGATIVE_GUEST` variant must return **exactly 99**; the positive variant
must return **exactly zero**. It checks zeroed BSS and explicitly initialized
`.data`, which become meaningful after a real MCU reset/vector startup.

The private exact-source carrier [run #39146202030](https://github.com/claritas-viz/claritas-sync/actions/runs/39146202030)
compiled and executed both host variants under ASan+UBSan. It also compiled the
actor firmware for Cortex-M3 and combined it with the kernel in a relocatable
ARM object using `-nostdlib -nodefaultlibs --no-undefined` with **no remaining
named unresolved symbols**. Five mirrored file Git blob hashes matched the
source commit `db7badfe84bc7fca71b8fa4d7ecd6d06be658a84`.
[Evidence artifact](https://github.com/claritas-viz/claritas-sync/actions/runs/39146202030/artifacts/12142903139)
is temporary and private.

**QEMU milestone (2026-10-18):** the checked-in startup assembly,
linker script, and `tests/freestanding_actor_kernel_qemu.py` now build ELF32
no-libc binaries for `lm3s6965evb`, initialize BSS and `.data` at reset,
validate the vector/Thumb entry and memory segments, and boot both C-kernel
variants. [Private exact-source run #39148351438](https://github.com/claritas-viz/claritas-sync/actions/runs/39148351438)
returned **0** for the positive firmware and **1** for the deliberately
failing firmware, both with the expected semihosting output. The test also
passed 2/2 host CTests, 100,000 model operations, ASan/UBSan and checks
of eight exact source Git blob hashes. [Evidence artifact](https://github.com/claritas-viz/claritas-sync/actions/runs/39148351438/artifacts/12144655481)
is private and temporary.

The CMake test `freestanding_actor_kernel_cortexm_qemu_positive_negative`
is registered when clang, readelf and QEMU are available. CI requiring Cortex-M
runtime verification should set `-DORE_REQUIRE_CORTEXM_QEMU=ON` to **fail
configuration** rather than quietly skip the gate if a tool is missing.

The C actor handler is hand-authored, **not compiler-generated Oreslang actor
code**. No claim of source-actor semantics, Oreslang actor ABI integration,
hardware memory protection, multi-core synchronization or safe raw-pointer
capabilities follows from these checks.

## Cooperative scheduler progress (bounded host refinement)

For a continuously runnable target slot t and scheduler cursor c, define
rank r = (t + N - c) mod N, where N is the fixed slot count. The scheduler
selects the first event-ready slot s in circular order. If s is not t,
then distance(c,s) < r, and the next cursor is (s+1) mod N. Consequently
the new rank is r - distance(c,s) - 1, strictly smaller and nonnegative.
With r initially at most N-1, the target is selected within N tick calls.
This argument allows other actors to become runnable or retire between
ticks, but excludes spawn/reset changing the cursor, target invalidation,
non-returning handlers, and concurrent access. Spawn currently also moves
the scheduling cursor, so the rank argument does not establish progress
under unrestricted admission churn. This is not a wall-clock or WCET bound.

The host test `freestanding_actor_scheduler_rank` checks 32,768 concrete
one-step states: every cursor, every target, every ready mask containing
the target, and four non-target event kinds (delivery, retirement, damaged
metadata, and handler failure). It uses an independent minimum-distance
oracle and checks the concrete cursor, target delivery or rank decrease.
The finite test is not an exhaustive enumeration of all concrete heap
states; the rank argument abstracts away payloads and non-selected slots.
No guest or hard-real-time certification follows.

### Admission churn: stronger finite abstraction

A separate exhaustive graph over (active-slot mask, cursor) rotates the
continuously runnable target to slot zero. It overapproximates spawn by
allowing any inactive non-target slot, and overapproximates a bypassing
tick by allowing any active slot before the target to deliver or retire.
Stop, send and rejected admissions do not change the projected state.
Target delivery is terminal; reset, target invalidation, concurrent access,
non-returning handlers and corrupted kernel cursor are excluded.

The graph checker explores all 1,024 abstract states and 7,168 edges,
rejects cycles using DFS gray-state detection, and computes the maximum
number of bypassing tick edges on any path: 127. Under the abstraction's
assumptions this bounds selection by 128 successful scheduler tick calls,
even with admission churn. The eight-tick bound above is tighter when
spawn does not change the cursor. The 128-tick bound is conservative,
not necessarily attainable in the concrete runtime. The abstraction
does not prove concrete compiler-generated handlers terminate, guarantee
time between calls, or establish a wall-clock deadline. A separate
machine-checked full implementation refinement remains future work.
