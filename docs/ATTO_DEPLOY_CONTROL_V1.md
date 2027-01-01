# Control endpoint for `atto deploy` v1

A running Atto process can open a Unix socket through which a separate
controller changes the code of its live actors. The controller is the
`atto-deploy` command in [atto-deploy.rs](https://github.com/atto-lang/atto-deploy.rs).
No process is started or stopped.

The endpoint (`runtime/AttoDeployControlV1.{h,c}`) adds no deployment rules. It
passes requests to the cohort API described in
[ATTO_ACTOR_HOT_DEPLOY_V1.md](ATTO_ACTOR_HOT_DEPLOY_V1.md), or to another runtime
through a table of the same operations (`AttoDeployTargetV1`).

## Use

The host opens the endpoint, offers its cohorts and calls poll from one control
thread that is not an actor carrier:

```c
AttoDeployControlV1* control;
atto_deploy_control_open_v1("/run/shop/deploy/ctl.sock", &control);
atto_deploy_control_add_cohort_v1(control, "pricing", "Pricing", pricing_cohort);
while (running) atto_deploy_control_poll_v1(control, 100);
```

The operator then runs:

```sh
export ATTO_DEPLOY_SOCKET=/run/shop/deploy/ctl.sock
atto-deploy stage    --cohort pricing --image pricing-v2.so --sha256 "$DIGEST"
atto-deploy traffic  --cohort pricing --percent 1
atto-deploy inspect
atto-deploy traffic  --cohort pricing --percent 100
atto-deploy promote  --cohort pricing     # or: rollback, then abort
```

`$DIGEST` comes from the build record. Computing it from the file being
deployed would check nothing.

## Automatic canary

The process can run the whole rollout by itself:

```sh
atto-deploy stage  --cohort pricing --image pricing-v2.so --sha256 "$DIGEST"
atto-deploy canary --cohort pricing --steps 1,10,50,100 --samples 500 --step-timeout 120
```

At each step the new version must handle 500 good messages within 120 seconds.
After the last step it is promoted, and recorded if there is a store. It is
rolled back and dropped when it fails more often than `--failures` allows
(default 0) or a step runs out of time. A message that fails counts as a failure,
and so does an actor that the host calls unhealthy
(`atto_deploy_control_set_health_v1`).

- The canary runs inside `poll`. It goes on if the controller goes away.
- Other changes return `BUSY` while it runs. `atto-deploy rollback` stops it.
- A step that assigns no actor to the new version passes at once. With 48 actors,
  1 percent may be none.
- A version with another state layout takes the single step 100. It cannot be
  rolled back: after a failure the canary is `halted`, and the actors stay on the
  new version until an operator acts.
- If the process dies during a canary, the next one runs the old version.

### One canary in several processes

With several `--socket` options, `atto-deploy canary` decides once for all of
them. Each process runs a *held* canary: after a step has passed it waits, and the
command releases the step when every process has passed it.

- One process that rolls back takes the version back from all of them. So do
  more than `--failures` failures in all processes together, and a process that
  no longer answers.
- `--samples` is for each process. A step in which a process has no actor on the
  new version passes there at once.
- The canary needs the command. If it stops, every process takes the version
  back when its step runs out of time.
- After the last step the processes promote one by one. If one of them fails in
  that moment, the others may already run the new version. The command then shows
  the outcome of each and exits with status 4.

The rule is `canary_held_decide` in atto-common-source
`stdlib/core/canary_control.atto`.

## Surviving a restart

Without a store, a restarted process runs the code it was built with. With one,
it runs the last promoted version:

```c
atto_deploy_control_open_v1("/run/shop/deploy/ctl.sock", &control);
atto_deploy_control_use_store_v1(control, "/var/lib/shop/deploy", BUILD_COMMIT);
AttoActorImageV1* image;
if (atto_deploy_control_restore_v1(control, "pricing", "Pricing", &image) != ATTO_DEPLOY_OK) report();
if (!image) image = built_in;
/* spawn the actors from image, open the cohort with it, add the cohort */
atto_deploy_control_started_v1(control);   /* once the service is healthy */
```

- **What is kept.** Staging copies the image into the store, so the original file
  can go away. Promoting writes a small record that names the copy by SHA-256.
  A version that was staged or had traffic but was never promoted is not kept.
  Neither are actor state and operation receipts.
- **Going back.** To return to an earlier version after a promote, stage and
  promote that version. The record follows.
- **At start.** The copy is loaded only if its bytes still match the recorded
  digest. A damaged record or image is reported and never run.
- **Crash on start.** Each start is counted before any code of the image runs,
  and `started` resets the count. After three starts without it, the built-in
  version runs until something is promoted again. A host that never calls
  `started` therefore loses the promoted version at its fourth start.
- **Ordinary releases win.** A record made on another base build is deleted, even
  if that build comes back later.
- **Failed writes.** If the store cannot be written, staging is refused. A
  promote still happens, its reply shows that a restart would run something
  else, and the write is tried again at each following request.
- **One process per store.** A second process gets `BUSY`. The directory must be
  private to the user, like the socket's.

If the host promotes through the cohort API directly, the store does not see it
and keeps the earlier record.

## Who may connect

- The socket's directory must belong to the process's user and give no access to
  group or others. Otherwise open fails.
- Each connection must come from the same user (`SO_PEERCRED` or `getpeereid`).
- Staging loads code into the process, so anyone who can run programs as that
  user can deploy. There is no finer authority or audit log yet.
- The endpoint never listens on a network. From another machine, `atto-deploy`
  forwards the socket through an SSH login of the same user.

## Protocol

One request per connection. A request is one line of at most 4,096 bytes with
tab-separated fields, starting with `atto-deploy-control/1`:

| Request | Fields after the version |
|---|---|
| Inventory | `inspect` |
| New operation ID | `issue`, cohort |
| Stage | `stage`, cohort, namespace, sequence, epoch, SHA-256 (lower-case hex), absolute path. Then, if wanted, `argument:N`: actors with equal values of their Nth constructor argument, counted from 1, get the version together |
| Traffic | `traffic`, cohort, namespace, sequence, epoch, basis points (0 to 10000) |
| Promote or abort | `promote` or `abort`, cohort, namespace, sequence, epoch |
| Start a canary | `canary-start`, cohort, namespace, sequence, epoch, basis points of each step (`100,1000,10000`), then `samples,milliseconds,failures`: the first two per step, the last in total. A final `,held` makes it wait after each step |
| Release a held canary | `canary-continue`, cohort, namespace, sequence, epoch of the step |
| Stop a canary | `canary-cancel`, cohort, namespace, sequence |
| Look up a receipt | `receipt`, cohort, namespace, sequence |

The reply starts with `atto-deploy-control/1`, the numeric status and its name
(`AttoDeployStatusV1`). `key<TAB>value` lines follow, and the last line is
`end`. A reply without `end` was cut short and must be treated as lost.

`inspect` shows the version that runs now as `stable`, and the one the next
process would run as `after_restart`. Both are a digest or `host`, the built-in
version. `unconfirmed_starts` appears when starts have been counted. The reply to
`promote` has the same lines. After a canary has started, `canary`,
`canary_step`, `canary_samples` (in this step) and `canary_failures` follow. A held canary
also has `canary_waiting`: 1 when its step has passed and can be released. Another
epoch gives `STALE_EPOCH`, a step that does not wait `BUSY`, and a canary that is
over `NO_CANDIDATE`. `held_canary 1` at the top of the inventory says that this
endpoint knows them.

`key argument:N` after `candidate` shows what the staged version's actors are
chosen by; without the line it is the actor's own key. `rollout_key 1` at the top
says that this endpoint knows such keys, and an older one refuses the longer
`stage` request. Cohorts of source actors refuse it too, because their host gives
each actor its key (`atto_actor_cohort_add_v1`; `atto_deploy_text_key_v1` makes one
from a text). See [Rollout by customer](general-actor-hot-upgrade-v1.md#rollout-by-customer).

For a change, `ran 1` means the operation ran, now or earlier (`replayed 1`), and
`result` is its outcome. `ran 0` means nothing ran for this request.

`inspect` prints `unknown` for the traffic share and the images if the host has
changed the routing itself, because the endpoint did not see that change.

## Lost replies

A controller asks for an ID, sends the change under it, and on doubt sends the
identical request again. The change runs at most once, and a resent `stage` does
not load the file again. If no reply ever arrives, look the ID up with `receipt`.
Receipts live in memory: after a restart, old IDs return `OUTCOME_UNKNOWN`. The
32 most recent IDs of each cohort are kept.

## Limits

- One process per socket. `atto-deploy` can change several processes with one
  command, also on other machines; the processes do not know about each other.
- Native programs only: cohorts of source actors (`AttoActorCohortV1`), and
  [general actors](general-actor-hot-upgrade-v1.md#with-atto-deploy) compiled by
  atto-source.llvm or atto-source.cranelift.
- If the host runs its own canary through the cohort API, `inspect` does not show
  it and changes return `BUSY`.
- Receipts and actor state do not survive a restart.
- The store has been tested against killed processes, not power loss.
- A client that stalls keeps others waiting for up to 2 seconds. `poll` itself
  waits that long only for a client that does not read its reply.

## Test

`tests/atto_deploy_general_actors_v1.mjs` covers general actors with the same
`atto-deploy` binary.

`scripts/test-atto-deploy-control-v1.sh` compiles real actors, starts a process
with 48 of them under constant load, and deploys to it with the `atto-deploy`
binary. After every step it checks which code each actor ran, that no message was
lost or repeated, and that actor state was kept. A second program sends malformed
and hostile requests. A third part kills processes with `SIGKILL` and restarts
them on the same store, with crashing versions, damaged files, a store that
cannot be written and a new base build. A fourth changes three processes with one
command while one of them loses replies, hangs or dies. A fifth lets canaries
promote and roll back by themselves. All run at -O0 and -O2 with ASan and UBSan.
