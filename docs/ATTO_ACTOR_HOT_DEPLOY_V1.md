# Atto actor hot deploy v1 — native LLVM, same OS process

Status: **executed compiled-guest evidence on this backend** (macOS arm64
locally, Linux in CI). Implements the native side of the deployment
contract in atto-spec `architecture/actor-deployment-api-v1.md`; the
portable decision logic lives in atto-common-source `stdlib/{core,alloc,std}`
(`deploy_route.atto`, `code_lease.atto`, `deployment.atto`).

## What changes, what does not

A native source actor's state lives in the runtime-owned `OresActorI64Heap`;
compiled code only reaches it through field-slot calls. A deploy therefore
swaps the compiled DATA receiver and nothing else:

| unchanged | changes |
| --- | --- |
| actor ID / incarnation, mailbox, heap, supervised scheduler ref, parent link | receiver function, image lease, per-incarnation code generation |

## Pieces

- **Compiler**: every native actor type emits an immutable
  `atto_actor_<Type>_abi_v1` descriptor (`backend/AttoActorCodeImageV1.hpp`):
  magic, ABI version, field count, state-schema id, DATA-protocol id, flags,
  parent CONTROL-contract id. Identifiers, not authority.
- **Code route** (`SourceActorBootstrap`): `atto_source_actor_publish_code_v1`
  records a pending route under a generation CAS; the actor adopts it at the
  start of its next DATA turn on its own lane. A turn never mixes images, and
  only the actor drops its lease on the image it left.
  `atto_source_actor_spawn_leased_v1` spawns an incarnation that leases its
  image from birth.
- **Deployment** (`AttoActorDeployV1.{h,c}`): load an independently compiled
  shared object (`dlopen` RTLD_LOCAL, SHA-256 provenance), stage with
  descriptor compatibility, keyed cohorts with basis-point weights and
  routing-epoch CAS (serialized controller; sequential member publication), health from receipts plus an
  optional host predicate, promote / abort, and retire only at zero leases.

## Supervisor / actor seam

A swap keeps the incarnation, so the root supervisor's link and terminal
notices are untouched across v1 -> v2 -> v1. A **restart** is a new
incarnation: `atto_actor_cohort_restart_member_v1` (after the parent has
stopped and joined the failed child) spawns it from the image currently routed
for the member's key, leased, and rebinds the member. During a canary a
restarted canary key comes back on the candidate; after rollback, on stable.
The descriptor's CONTROL-contract id must match at staging.

## State schema changes (derived migration)

The compiler also emits `atto_actor_<Type>_fields_v1` (per field: name id,
type, mutability, constant initializer) and descriptor word 7, the heap slot
capacity. When a staged candidate's state schema differs, the deploy layer
derives a migration (atto-spec #662 §3, #684): fields with the same name and
type are carried, and newly added fields take their compile-time constant
initializer. A removed or renamed field (renames are never inferred), a
retyped field, or a new field without a constant initializer needs a migration
block (below); without one it is refused at staging (`ATTO_DEPLOY_INCOMPATIBLE`).

On adoption the actor's own lane runs `atto_actor_heap_migrate_v1` (llvm
#2146): a fresh heap with the same incarnation, then a pure bounded transform,
then the old heap scrubbed. Heap and handler are published together. If the
migration fails, the old heap and route stay live and the member reports
unhealthy (`atto_source_actor_route_failure_v1`). No publication may supersede
an unadopted migration (`ATTO_ACTOR_CODE_MIGRATION_PENDING`).

Without a `downgrade to` block in the candidate, a migrating candidate is
promote-all or abort-before-routing. A partial canary, or moving migrated
members back, returns `ATTO_DEPLOY_ROLLBACK_UNAVAILABLE` (9) (#662 §5). The old heap is not
retained across a canary.

### Migration blocks

The syntax and rules are in atto-spec, `proposals/actor-upgrade-from-syntax-v1.md`.
Cranelift, Java and .NET compile the same files from
`tests/fixtures/atto-actor-migration`.

```atto
upgrade from (int total, int count, int scratch) as |old, s| -> {
  s.sum = old.total;
  s.average = if old.count eq 0 then 0 else Integer.div_trunc(old.total, old.count) fi;
  drop! old.scratch;
}
downgrade to (int total, int count, int scratch) as |cur, s| -> {
  s.total = cur.sum;
  s.scratch = 0;
  drop! cur.average;
}
```

- The header lists every field of the other version, in any order. A block
  applies only if the names and types match exactly. An actor may have several
  `upgrade from` blocks, so it can skip versions.
- A field with the same name on both sides is carried unless it is assigned.
  Any other new field needs a value (`E_UPGRADE_FIELD_UNSOURCED`), and any
  other old field must be read or dropped with `drop!`
  (`E_UPGRADE_FIELD_UNDISPOSED`).
- A block may use constants, arithmetic and conditionals over the old fields.
  Calls, `self`, output and reads of the new state are refused.
- If its arithmetic fails (overflow, division by zero), the actor keeps its old
  state and code. It then accepts only code for that old schema.
- A written block wins over the derived rules. The target's `upgrade from` is
  tried first, then the source's `downgrade to`.
- With a `downgrade to` for the stable version, a candidate may take part of the
  traffic, be routed back, and be rolled back by the canary controller. Writes
  made on the new version are converted, not lost. Whatever the block drops is
  gone.
- `on_start` still does not run on an upgrade, but a block may assign the field
  it would have set.
- The image that holds a block stays loaded until every actor has run it.

Gate: `scripts/test-atto-actor-migration-v1.sh`.

## Actor source forms

Both handler forms compile to the same image, and the gate runs in full on
each (`ATTO_GATE_FORM`):

- `receive(ActorMail<int> mail): void`, or `-> void :: ... end`: the form
  atto-spec chapter 05 requires. Fields are declared in a
  `state { let int f: 0 }` block or as plain `let int f = 0;`. Either way they
  are sealed in an ordinary actor: only `self.handle_state(critical-write |s| -> { ... })` and
  `self.handle_state(critical-read |s| -> ...)` reach them, and `self.f` is
  `E_SEALED` (atto-spec decision 2026-12-22). The message is
  `mail.value`; a bare `mail` is an error. `self.send(x)` is optional and must
  come last. Its value is recorded as the turn's result (0 without one). There
  is no output subscriber on this runtime.
- `pub fnc on_message(int amount): int`: the older form. It reaches fields
  through the same `self.handle_state` guards; direct access is `E_SEALED`.

A receive actor has the DATA protocol `on_message(int)->void`, the same string
and id as Java and Cranelift. The two forms are different protocols, so a
hot upgrade between them is refused; moving an actor to `receive` needs a
restart. Both ways of declaring fields give the same schema, so versions can mix them.
`self.send` is not part of the protocol id on any backend, so a version that
stops replying is not detected at staging.

`receive(ActorMail<String> mail)` compiles for the hosted HTTP runtime and has no hot
deploy fixture yet. Refused with a reason: other message types, `on_start`, actor methods, other
effects in `receive`, and Wasm or embedded targets.
A receive body may also bind ints (`val x = ...;`) and update a field with
`+=`, `-=` or `*=`. The state can be attached from outside the actor, before or
after it, with `define state on actor Counter as { ... }`; it compiles to the
same image as an inline `state` block. An actor has exactly one of the two.

### `on_start`

`on_start(): void using state.write { ... }` runs once per incarnation, after
the field initializers and before the first message. Consequences for deploys:

- A hot upgrade or a rollback keeps the incarnation, so it never runs
  `on_start`. A restart is a new incarnation and runs the `on_start` of the
  image it starts on.
- A field may be declared without a value (`let int total;`) only if
  `on_start` assigns it before any read. The compiler proves this; nothing
  defaults to zero.
- If `on_start` panics, the incarnation never becomes ready, no message runs,
  and the root supervisor gets the panic. Other actors keep running.
- A field that is new in the candidate and assigned by its `on_start` has no
  value an upgraded incarnation could take, even when it also declares one. Unless
  an `upgrade from` block assigns it, the candidate is refused (`ATTO_DEPLOY_INCOMPATIBLE`, "computed" in the
  compile-time check).

`on_start` must declare the guards it uses (`using state.read, state.write`).
On `receive` the clause may be left out, as in the chapter 05 example, but a
clause that is written must cover the guards used.

Refused with a reason: other message types, printing from an actor, actor
methods, other effects in a hook, and Wasm or embedded targets.

## Loading an image

`atto_actor_image_load_verified_v1` takes the SHA-256 the caller expects. The
file is read once, checked, and a private copy of those bytes is loaded, so:

- a file with any other digest is refused before any of its code runs;
- replacing the file during or after loading changes nothing.

Take the expected digest from an authenticated source such as the release
record. Computing it from the file being loaded proves nothing. Signatures and
the libraries an image links to are not checked here.
`atto_actor_image_load_v1` skips the comparison and is for local development.

## Operation receipts

A controller that loses the reply to a request can send it again safely. Get
an ID with `atto_actor_cohort_operation_issue_v1`, then pass it to
`atto_actor_cohort_operation_submit_v1` with a stage, traffic, promote, abort,
canary start or canary cancel request.

- Same ID, same request: it runs once, and later calls return the first
  receipt. This includes refusals, so a retry after fixing the cause needs a
  new ID.
- Same ID, different request: `11 OPERATION_CONFLICT`.
- The last 32 receipts are kept. An older ID is `12 RECEIPT_EXPIRED` and never
  runs again. So is an ID that a later one overtook.
- An ID from another cohort, or from before a process restart, is
  `13 OUTCOME_UNKNOWN`. Inspect the cohort instead of resending.

Receipts are in memory only. The direct calls (`set_traffic` and so on) still
work and leave no receipt. The rules are shared with every backend:
atto-common-source `stdlib/core/deploy_receipt.atto`.

## Automatic canary control

`atto_actor_cohort_canary_start_v1` takes the traffic steps, the successes
needed per step, a per-step deadline and a failure limit. The host then calls
`atto_actor_cohort_canary_tick_v1` with a nondecreasing time; the controller
owns no thread or clock. It advances, promotes or rolls back using the shared
rules in atto-common-source `stdlib/core/canary_control.atto`.

- Only turns the candidate image ran are evidence
  (`atto_source_actor_code_evidence_v1`).
- Crashes, refused adoptions, failed host health checks and lost candidate
  incarnations are failures. Silence until the deadline also rolls back.
- `atto_actor_cohort_try_send_v1` rechecks eligibility for every message and
  returns `NO_ELIGIBLE_ROUTE` (10) instead of rerouting. With a failure limit
  of 0, the first bad member fences the whole candidate before the next tick.
  Direct sends to an actor ID bypass this check, and messages already queued
  are not recalled.
- A schema-changing candidate without a `downgrade to` block goes straight to
  100% and is promoted only after every actor has migrated. If it fails it is fenced and HALTED, because it
  cannot roll back; an operator decides.
- Not covered: latency or backlog signals, controller state that survives a
  process restart, and coordination across processes.

A crashed canary used to make `set_traffic(0)` fail and return the healthy
canaries to the bad image. A stopped member is now only reassigned.
## Compile-time upgrade check

Staging refuses a bad upgrade late, when the image is already built. The
compiler applies the same rules earlier (atto-cbc21 HU02, HU03):

```sh
oreslang-llvmc --target=host --actor-state-manifest=v1.manifest counter-v1.atto > v1.ll
oreslang-llvmc --target=host --upgrade-from=v1.manifest \
  --actor-state-manifest=v2.manifest counter-v2.atto > v2.ll
```

The manifest is a small text file with each actor's fields, message protocol
and supervisor contract. If any actor of the previous version cannot be
upgraded in place, the second command exits non-zero, writes no IR and no
manifest, and names the field:

| Diagnostic | Cause |
| --- | --- |
| `E_UPGRADE_MIGRATE_MISSING` | field removed, renamed or retyped, and no `upgrade from` block names exactly the previous fields |
| `E_UPGRADE_FIELD_UNSOURCED` | new field without a literal initializer |
| `E_UPGRADE_SEAM_INCOMPATIBLE` | message protocol, supervisor contract or receiver profile changed |
| `E_UPGRADE_ACTOR_REMOVED` | actor missing from the new version |
| `E_UPGRADE_MANIFEST_INVALID` | manifest torn, edited or of another format |

Limits: the check is opt-in, and it is only as good as the manifest it is
given. Nothing proves that the manifest describes the image that is running,
so staging keeps its own check. The options need a native target and reject
every other compiler option, because other modes would skip the check.

Gate: `scripts/test-atto-actor-upgrade-check-v1.sh`. It compares the
compile-time verdict with the real `atto_actor_cohort_stage_v1` on every
ordered pair of 312 generated schemas, including the retyped fields that have
no `.atto` fixture.

## Generated interface files

```sh
oreslang-llvmc --target=host --actor-abi=counter.attoabi \
  --actor-interface=counter.attoi counter.atto > counter.ll
```

| File | For | Contents |
| --- | --- | --- |
| `.attoabi`, profile `atto-actor-image-int-v1` | a host that loads the image | exported symbols, message and result type, the three compatibility IDs, state slots in heap order (field `i` is at byte `8 * i`), and migration headers in the order the code reads them |
| `.attoi`, format `atto-actor-interface-int-v1` | a sender, or someone planning an upgrade | what the actor receives and replies, its state by name, and the versions it upgrades from and downgrades to |

- `upgrade_value` is what a derived upgrade gives the field when it is new.
  `null` means there is none, because `on_start` or a computed initializer
  sets it.
- An empty `replies` means the source has no `self.send`. The image then
  returns a filler 0, which is not a reply. The image says the same in
  `atto_actor_<Type>_traits_v1`: its size in bytes (16), then 1 or 0. This host
  does not read that table, and the state manifest does not record it.
- `messages_sha256` covers the first line of `.attoi`, `state_sha256` the lines
  from `"state"` to `"downgrades_to"`. Each is the SHA-256 of the format name,
  `:messages` or `:state`, a zero byte, and those lines with their newlines. A
  change inside a handler moves neither.
- `not_covered` lists what the file does not say. Its absence is not a promise.
- Like the manifest, both files are descriptions. Nothing in them proves which
  image is running.

The options need a program with exactly one actor, `receive(ActorMail<int>)`
and int fields. Anything else is refused with `E_ACTOR_INTERFACE_UNSUPPORTED`
and leaves no file. atto-source.cranelift writes the same bytes from its own
parser, and both repositories test against the same reviewed files.

Gate: `scripts/test-atto-actor-interface-v1.sh`. A C host that knows the actor
only from its `.attoabi` checks every value against the compiled image.

## Shared upgrade rules

atto-common-source `stdlib/core/deploy_upgrade.atto` states the rules above once
for every backend. This runtime keeps its own C code, and a gate compares the
two: it compiles the shared file with this backend, then checks descriptors,
staging, traffic, the state of live actors, and what an actor accepts after a
failed migration. If either side changes alone, the gate fails.

`upgrade_mail` is checked against the shared vectors only. This runtime refuses a
candidate with another DATA protocol, so it never holds mail that the new code
cannot read.

Gate: `scripts/test-atto-stdlib-deploy-upgrade-v1.sh`.

## Scope limits (fail closed)

Synchronous scalar receivers only (the suspending Task profile is refused).
Native actor fields are int-only today, so the retype refusal is implemented
but has no fixture yet. One process; volatile receipts. Health is receipt- and predicate-based. The UHL-1 `ores_hot_load_v1.h` adapter is unchanged.

## Gate

```sh
ATTOLANG_LLVMC=build/oreslang-llvmc CLANG=<llvm clang> \
ATTO_COMMON_SOURCE=<atto-common-source checkout> \
  scripts/test-atto-actor-hot-deploy-v1.sh
```

48 actors in one process: schema-change refusal, actual 1% and 10% canary (exact bucket
set), stale-epoch rejection, supervisor restarts during canary and after
rollback, full rollout + promote, unhealthy 25% canary detected and rolled
back with acknowledged writes kept, image unload only after leases drain,
same PID and actor IDs throughout; plus the shared `deploy_route.atto`
compiled by this backend against the shared vectors and the native runtime.
The canary case injects a frame-admission fault after the loaded actor has
executed its compiled handler. The root receives exactly one PANIC after
physical finalization, a stable sibling continues serving, and the host
restarts the retired child on the candidate image. The source-actor test
covers the runtime root supervisor; nested Director policy is a separate gate.
`atto_actor_on_start_v1_test.c` covers `on_start`: a message sent before the
actor is ready, upgrade, rollback, restart on either image, a panic during
startup, and the refused new field.
-O0 and -O2, ASan + UBSan. On macOS use Apple clang as `CC`: Homebrew
LLVM 21's ASan runtime deadlocks in its own initialization on macOS 26.

`.github/workflows/atto-actor-image-cross-compiler-v1.yml` swaps int actors
between this compiler and atto-source.cranelift, in this host and in the
atto-polyglot-actors host. It pins both repositories. To try newer commits, start
it by hand with `cranelift_ref` or `polyglot_ref`.

## Qualification and open safety boundaries

Hosted run 48879009430 failed strict Linux C compilation on missing `pid_t` declaration. The test now explicitly imports POSIX types and adds actual 100-bps actor execution. Fresh qualification required. The loader is trusted-only: `dlopen` can run constructors or dependency initializers before descriptor checks, path hashing and loading are not bound to the same immutable file, and the 64-bit ABI hashes are compatibility identifiers, not authentication. Cohort updates publish per-member sequentially; failed compensation can leave some routes changed, and independent turns can observe transient routes. Do not claim atomic cohort publication or production artifact admission until these boundaries are fixed and tested. Keep draft.
