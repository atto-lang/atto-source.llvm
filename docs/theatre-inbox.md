# Durable Theatre inbox for the native LLVM host

There are two opt-in hosts. The managed Linux host starts native OresVM
actors and recovers their durable Counter turns automatically. The original
ticket controller supports manually coordinated recovery for ordinary
handlers. Each uses a separate dedicated database. Keep ordinary raw handles,
in-memory names and direct guest sends out of the durable path. They remain
volatile.

## Managed OresVM startup

From the repository root on Linux, install a C11 and C++20 toolchain, clang
and the SQLite development files. Use a private working directory.

```sh
root=$(mktemp -d)
bash ci/build_theatre_oresvm.sh "$root/build" sqlite
export ATTO_THEATRE_DB="$root/counter.db"
"$root/build/llvm" init 7 5 701 counter.main counter.alias
printf 'send counter.main 501 19\nstate counter.alias\n' | "$root/build/llvm" supervise 7 5
printf 'admit counter.alias 502 23\n' | "$root/build/llvm" start 7 5
printf 'state counter.main\n' | "$root/build/llvm" start 7 5
```

Run `init` once. It stores tenant 7, namespace 5, actor ID 701, both
addresses and the initial checkpoint in one transaction. Both addresses
resolve directly to the same logical mailbox. A supervisor owns the lifecycle
and never forwards application mail. The first state read returns 19. On the
last start, recovery applies the queued 23 before serving commands and the
read returns 42. Preserve the storage directory for subsequent starts.

To provision several actors together, append `--actor 702 counter.spare` to
the original `init` command. The inventory stays fixed. Names can change.
All commands use the tenant and namespace selected at startup.

- `resolve counter.main` returns a name, actor ID and binding revision.
  `addresses 701` lists all current bindings for that ID.
- `bind counter.queue 701` adds an alias. Given revision 9 in its receipt,
  `transfer_address counter.queue 701 9 702` moves the alias to actor 702.
  Use the actual revision from the receipt. An old revision is rejected.
  Previously admitted messages stay with actor 701. Read the new binding
  before running `unbind NAME ACTOR REVISION`.
- `admit_id 702 505 5`, `send_id 702 506 7` and `state_id 702` use the
  stable ID directly, even if the actor has no names. Retries must preserve
  the original route. The host rejects reuse of an ID-based message ID via
  an alias, even if it currently resolves to the same actor.
- `admit` reports a committed queue sequence. Supply a positive, stable
  message ID unique within the scope and a delta from 1 to 1,000,000,000.
  Retry ambiguous replies with the same binding, ID and payload.
- `drain` runs pending pure turns. `send` performs admission followed by a
  drain. Its first receipt confirms admission only. Inspect the subsequent
  processed and blocked counts. A rejected turn stays at its FIFO head.
- `start` checks the scope, inventory and compiled state descriptor, advances
  the owner epoch and rebuilds the native supervisor and supervised actors.
  `supervise` also waits for physical worker exit and permits up to three
  replacements after unexpected signals. EOF, normal errors, SIGINT and
  SIGTERM stop that loop. A service manager must restart a lost supervisor
  or launch the command on a replacement machine.

The trusted controller serializes proposals in this profile. The carrier runs
only the AOT transition. The controller commits the resulting scalar and the
input receipt under the current epoch. This profile links the restricted
`tests/theatre/Counter.atto` guest through the durable Counter v1 ABI. The
descriptor checks layout compatibility. Trusted deployment must authorize
the actual binary and authenticate callers. Keep stdin private. This is
neither a general Atto guest storage API nor a snapshot of a running VM.

SQLite holds an exclusive lock on local storage. For PostgreSQL build with
`postgres` instead of `sqlite`, install libpq development files and configure
`PGDATABASE` or `PGSERVICE` plus the connection settings for a dedicated
database. Use a direct session for the lifetime of the owner. Transaction
pooling breaks advisory lock ownership. The host fails on connection loss.
Fence the former primary before promotion and point a fresh process at the
promoted database. Session locks cannot arbitrate two writable primaries.
See the storage requirements below. Keep legacy and managed ledgers separate.

## Manual ticket controller

Provision a fresh, dedicated, access-controlled database once per tenant and
namespace. Keep the database identity stable across recovery. Use a private
SQLite path or compile with ATTO_THEATRE_PG and supply libpq connection info.
The PostgreSQL service must be independently reachable after worker loss.
Use authenticated TLS for remote access. Keep credentials outside source.

```cpp
// Outside actor threads. Generated callbacks must implement type 3.
using namespace atto::theatre;
Inbox controller(location, 7, 5, true); // provisioning only
controller.takeover(0);
controller.register_actor(100, 3);
auto address = controller.bind("orders.primary", 100);
controller.bind("orders.backup", 100);
auto sequence = controller.admit(address, 50001, 42);
Dispatch orders(controller, 100);
orders.one(std::chrono::seconds(5));
```

Use a single serialized controller thread per connection and one Dispatch per
logical actor per process. Keep the native ref private. Stop ingress and drain
before ordinary runtime shutdown. The host authenticates all operations and
supplies stable IDs and actor type mappings. Never let an arbitrary caller
provide an owner epoch, request a takeover or decide an uncertain outcome.
The controller uses blocking calls and must run off scheduler carriers.

## Replace a failed ticket worker

1. Confirm the old machine is stopped or externally fence its access to effect
   sinks and execution. A database epoch prevents stale ledger updates. It
   cannot kill a handler already dispatched on an isolated host.
2. Open the same database with provisioning disabled. Verify deployment and
   schema compatibility. Pass the authoritatively observed old epoch to
   `Recovery replacement(controller, old_epoch)` once. On conflict
   stop. Never loop until a takeover wins.
3. Recovery spawns all registered identities, up to 32 slots, in the fresh
   process. Restore application state separately before draining. Resolve
   names again. The queue holds the actor ID
   chosen at admission even if a name has since moved.
4. Inspect the FIFO head. For uncertain work, check an independent outcome
   ledger. Reconcile true only for proven completion, false only for proven
   nonexecution or an explicitly safe retry. Leave unknown outcomes blocked.
   Run `replacement.pump(timeout)` for one message per available actor per
   round. Check blocked IDs even when processed is zero. A timeout or error requires
   stopping and investigating before proceeding. Never resend blindly.
5. On ambiguous admission retry the original binding, payload and message ID.
   Exact retries recover the same sequence. Reuse with different content fails.

## Failure envelope

SQLite uses a local WAL with FULL synchronization. Preserve the live WAL with
the database. Never share a live WAL across machines. A lost disk requires
independent storage. The relocation test copies files only after all processes
have exited. PostgreSQL uses synchronous_commit=on and requires fsync. For
database machine failure configure a synchronous standby, monitor replication,
fence the original primary before promotion and route clients to the new
primary. The connector cannot ensure the server has a synchronous standby.
Asynchronous failover may lose acknowledged data.

One directory lock serializes admission, transfer, takeover and settlement.
There are 256 names per scope and 128 outstanding messages per actor. The
ledger retains completed rows for deduplication and needs a retention design
before unbounded production use. For ordinary tickets, handler return acknowledges processing only.
State, application effects and the completion row do not share an atomic
transaction. No exactly-once external effect guarantee is made.

## Execute

Run `bash ci/test_theatre_inbox.sh sqlite` with SQLite development files.
Run `bash ci/test_theatre_inbox.sh postgres` with local PostgreSQL server and
development tools as an unprivileged user. The latter starts two private
socket-only clusters, stops the synchronous primary and promotes the standby
on the same machine. The former controller must fail to admit on its old
connection. Both suites require Node.js for the supervised process checks.
The handoff job moves a synthetic, quiescent SQLite database and WAL to a
different Linux boot, recovers LLVM admissions with Cranelift, and runs the
next turn with Forge. This exercises machine replacement with surviving
storage. It leaves physical storage loss and live network partitions untested.

Run `bash ci/check_theatre_model.sh` with Z3. The inductive model assumes
atomic transactions and models one admitted input, one output, two possible
recipients and unbounded positive epochs. It checks conservation, routing and
owner fencing, exercises valid commit and relay paths, and requires witnesses
for four broken variants. It does not establish liveness or verify the C++
implementation against the model.

## Physical retirement after a timeout or transfer

Keep the dispatch object alive after a timeout. Poll `Dispatch::reap()` or
`Recovery::reap()` on its controller thread before discarding it or restarting
the actor. False means at least one handler may still run. Reaping releases
only a processed native receipt. It never settles or requeues durable work.
A lost ticket or failure to release one is an error and requires investigation.

If the handler returns but settlement loses authority, dispatch releases the
terminal receipt and reports the failure. A takeover still leaves the original
delivery uncertain. Resolve that outcome using independent evidence before
retrying. The Linux tests observe the actual native receipt while the handler
is held, after retirement, and after a separate process takes over mid-turn.

## Atomic scalar turns

Register an actor with an explicit initial scalar, for example
`controller.register_actor(600,3,0)`. This persists its execution mode in the
same transaction as registration. Omitting the third argument retains ordinary
ticket delivery. Deploy compatible controllers before opting in. Older binaries
do not know about this mode and must stay fenced after upgrade.

After takeover, run `pump_turns(controller, decide)` on the serialized host
controller alongside ordinary recovery. The callback takes logical ID, current
scalar state and input payload. Return an Inbox::Decision with the next scalar
and up to 32 outputs, each containing a scoped binding and scalar payload.
Provide a compatible pure handler for each registered type. Computation runs
outside the database transaction and may repeat. Never perform I/O, send
messages directly or mutate guest memory inside the callback.

The commit verifies epoch, input and destination revisions, then records
the checkpoint, input completion and ordered outputs together. On failure
the input stays queued. An output belongs to the actor selected at commit.
Each relay transaction enqueues and removes one output together. Negative
message IDs are internal. A full target retains pending work. Each sender
can hold 128 pending outputs. Inspect blocked IDs and continue pumping even
when no input completed. A cycle of full queues needs intervention.

These guarantees apply within one database. There is no external sink,
distributed transaction or arbitrary heap snapshot. Ordinary handlers still
use ticket settlement and uncertain-outcome recovery.
