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

## Scope limits (fail closed)

Same state schema only (schema change -> `ATTO_DEPLOY_INCOMPATIBLE`; state
migration is the actor-heap work). Synchronous scalar receivers only (the
suspending Task profile is refused). One process; volatile receipts. Health is
receipt- and predicate-based, not latency/backlog telemetry yet. The UHL-1
`ores_hot_load_v1.h` adapter is unchanged (still advertises no features).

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
-O0 and -O2, ASan + UBSan. On macOS use Apple clang as `CC`: Homebrew
LLVM 21's ASan runtime deadlocks in its own initialization on macOS 26.

## Qualification and open safety boundaries

Hosted run 48879009430 failed strict Linux C compilation on missing `pid_t` declaration. The test now explicitly imports POSIX types and adds actual 100-bps actor execution. Fresh qualification required. The loader is trusted-only: `dlopen` can run constructors or dependency initializers before descriptor checks, path hashing and loading are not bound to the same immutable file, and the 64-bit ABI hashes are compatibility identifiers, not authentication. Cohort updates publish per-member sequentially; failed compensation can leave some routes changed, and independent turns can observe transient routes. Do not claim atomic cohort publication or production artifact admission until these boundaries are fixed and tested. Keep draft.
