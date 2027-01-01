# Experimental native select guest path

From the LLVM checkout, use Node 22+, LLVM 19 llc, and a C++20 compiler.
The frontend checkout needs the structured lowerLiveSelectV1 export in
atto-source.js #1391. The fixture checkout needs the 27-case typed-v1
manifest in atto-platform-conformance #2461. The JS checkout supplies 18 shared rendezvous cases and 16
additional handle and width regressions, including the highest legal ordinal.
The native emitter passes an immutable array of slot numbers to the runtime.
Only actual endpoints and notification buffers are retained at admission.

```sh
node tools/select-v1/test.mjs ../atto-source.js ../atto-platform-conformance/fixtures/select-plans/typed-v1
```

Use LLC, CC and CXX to specify the executables. For a single input run

```sh
node tools/select-v1/emit.mjs ../atto-source.js input.atto >guest.ll &&
llc -filetype=obj -relocation-model=pic guest.ll -o guest.o &&
gcc -std=c11 -O1 -pthread -Isrc/main/cpp -c src/main/cpp/oreslang/runtime/NativeActorScheduler.c -o scheduler.o &&
g++ -std=c++20 -O1 -pthread -Isrc/main/cpp tools/select-v1/runtime.cpp scheduler.o guest.o -o guest &&
./guest
```

The emitter consumes the checked structured frontend directly. Each guest
has an LLVM entry point and separate functions for arm projections. Branches
guard reads and arithmetic. The trusted C++ ABI uses NativeDynamicI64ReadPlan
and one actor lane. It prints the full signed result. No JS runtime is
linked into the guest. Each draft publishes once. A receipt resolves its
projection by plan, version and key. All pending handles drain after a
mutation before a later cancellation can run. Contending invocations are
scanned in creation order, which can differ from JS subscription order.
This harness retains projection history for the bounded lifetime of main.

The straight-line copy-only frontend accepts buffered channel capacities
1 through 256 (independent logical bounds on fixed 256-slot rings), groups
of 2 through 64 and 64 outstanding continuations. A put_after delay is
0 through 60000 milliseconds. Admission computes a monotonic deadline.
Unchanged descriptors and pinned snapshots keep that instant. Disabling
an arm withdraws the wake without pausing elapsed time. A past deadline
is level-triggered until removed.

### Same-lane rendezvous

The paired native emitter opts into zero-capacity channels. A single
receive and a single send on the same actor lane commit as a pair.
The channel holds no queued payload. The pending send arm owns a copy
until a distinct wait matches it. The owner scans peers in admission order,
skips the current invocation and checks both reservations under the channel
lock against close. Losing registrations are revoked before waking a parked
peer. A cancelled or removed arm cannot satisfy a later receive.

```atto
val Channel<int> jobs = Channel.new<int>(0);
val SelectPlan<int> sends = SelectPlan.new<int>();
sends.put_write(1,jobs,40);
const Future<Selection<int>> sent = select from sends;
const int value = await select<int> { case jobs >> val x -> x + 2; };
await sent;
return value;
```

An immediate writech needs an already waiting reader. Otherwise it reports
E_LIVE_WRITE_WOULD_BLOCK. Groups may mix buffered and zero-capacity inputs. Each selected
unbuffered input needs a distinct pending sender. The matcher may reassign
a flexible sender to satisfy a quorum. No partial match consumes a value.
The owner locks all channels in identity order, captures notifications and
commits the selected queue heads and sender receipts together. Capacity
notifications run after the owner releases every lock and retires all
participating waits. The emitter opts into mixedGroups in the structured IR.
The JavaScript emitter runs the same handoffs. Native
hosts share a Plan::Lane across participating plans and construct the
channel with that lane. Raw queue probes never accept a handoff.

### Suspension and shutdown

Each await ends its current LLVM function and passes the following
continuation to the actor driver. The checked profile permits await at
statement boundaries and in complete initializers. Locals persist in the
actor frame. Already settled selections resume in a loop on the same turn.
For a pending timed selection the driver parks the earliest active timer,
retains the original DATA envelope and returns the worker to the scheduler.
The WAKE callback authenticates the envelope and wake generation, drains
ready selections and resumes the saved function once the join is settled.

The test flag `--stop-on-park` seals the actor at its first actual park.
The retained cleanup callback cancels pending waits and clears the frame
before the scheduler acknowledges abandonment. The driver checks outstanding
wake and DATA credits before teardown. It reports E_SELECT_STOPPED for that
test path. A pending join without a timer reports E_LIVE_SELECT_NO_PRODUCER
because this closed driver has no external producers. Production CLI
integration, external producers, cross-actor handoffs and ownership
transfer remain outside this profile.

The frontend recognizes a contextual ArmHandle type. Capture it for an
existing key, including a disabled arm. Both emitters reject missing keys
before generating output. Handles are opaque and scoped to one activation.

```atto
p.put(7, jobs);
const ArmHandle old = p.arm_handle(7);
p.edit {
  p.put(7, replacement);
  p.remove_arm(old);
};
```

Here the removal is a no-op. The replacement remains active.
remove_arm(token) rejects stale, missing and foreign tokens without editing
the plan. Pause and unrelated edits preserve identity. Replacement creates
a new token even for the same channel. The host APIs also expose these operations.

Run z3 tools/select-v1/capacity.smt2 for the lock-held ring arithmetic
model. Expected results are four unsat checks and one sat mutant. The
model assumes serialized queue updates and does not prove synchronization.
