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

## Found by service name

Instead of a path, a host can give the name of its service:

```c
atto_deploy_control_open_service_v1("pricing", &control);
```

`atto-deploy inspect --service pricing` then finds every process of that service,
and `--host web1 --host web2` finds them on other machines. There is no registry:
the directory is the list.

- **Path.** `DIR/SERVICE/PID.sock`. DIR is `$ATTO_DEPLOY_DIR`, or
  `/tmp/atto-deploy-UID` with the number of the process's user. A process whose
  name is taken uses `PID-1.sock` and so on.
- **Name.** `a` to `z`, `0` to `9`, `.`, `_` and `-`, starting with a letter or
  digit, at most 48 bytes.
- **Access.** Both directories are made with mode 0700. One that belongs to
  another user, or that others can enter, is refused.
- **After a crash** the socket file stays until the next process of the service
  starts and removes it. Until then `atto-deploy` reports a process that does not
  answer, because a busy process can look the same.
- **Starting together.** A process holds a lock on `DIR/SERVICE/.lock` while it
  removes dead sockets and creates its own. On macOS, opening that file with
  `O_CREAT` can fail with ENOENT while another process makes it. Try again then.
- **systemd.** With `PrivateTmp=yes` the operator sees another `/tmp`. Set
  `ATTO_DEPLOY_DIR` to a private directory, for the service and for the operator.

A runtime of another backend that follows these rules is found in the same way.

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

## Tenants

A process that runs tenants in VMs can offer the programs that they run. Each program is one cohort, and its members are
tenants:

```c
AttoVmCDeployOptions options = {.service = "shop"};
AttoVmCDeploy* deploy = atto_vm_c_deploy_new(host, &options, &status, why, sizeof why);
atto_vm_c_deploy_offer(deploy, "checkout", library, why, sizeof why);
OresVmCVm* vm = atto_vm_c_deploy_open(deploy, "checkout", "customer-17", &limits, &status);
while (running) atto_vm_c_deploy_poll(deploy, 100);   /* on a thread that does nothing else */
```

These functions are in `TenantVmCApi.h` from version 9 on, and `TenantVmDeploy.hpp` has the same for C++. An image is a
library from `atto-lower-guest`, so use `--image` and not `--source`.

- **A tenant switches as a whole**, by a [hot upgrade](TENANT_VM_HOT_UPGRADE_V1.md). Percentages count tenants. Which ones
  try a version follows from the version and the tenant's name, so it is the same in every process, and a tenant that is
  opened meanwhile starts on the code that it would have been switched to. `--key-argument` and `--drain-policy` are refused.
- **What has to fit.** The actors that both versions have need the same numbers, messages and form of state, because going back
  is an upgrade too. One version may have more kinds of actor after those.
- **Added kinds.** A tenant goes back to a version without a kind only when it has no actor of that kind, and no `main` that
  could start one. Until then it keeps the newer code and is tried again every second, like one without the memory below. So do
  not rely on `rollback` alone for a version whose new actors live long: deploy a corrected version that has the kind too.
- **Late tenants.** A tenant with a turn in progress switches when that ends. The change is accepted without waiting for it.
  `on_candidate` counts the tenants that have switched. Until all have, no step of a canary passes, and `promote` and
  `abort` return `BUSY`. `poll` tries them again.
- **No memory.** A tenant whose limit has no room for the new version keeps its code and is tried again every second. It counts as
  unhealthy and as a failure of a canary, and `promote` stays `BUSY` while there is one. `rollback` and then `abort` always
  end such a deploy. If a tenant has no room to go *back*, `abort` does not wait for it. It is then the only one that still
  runs the dropped version, `stable_unhealthy` counts it, and the version stays loaded until it can switch or has ended.
- **Canary.** A good message is a turn that ended well on the new version. These are failures: an actor that restarts or is
  terminated, a tenant that fails as a whole, and one that lacks the memory to switch. All customers of one tenant count
  together, so one busy tenant can supply all the evidence for a step.
- **Health.** A tenant is unhealthy if it had such a failure since it got its present code.
- **Few tenants.** With ten of them, 1 percent is probably none, and that step passes at once.
- **After a restart.** With a store, tenants are opened on the promoted version. Without one they start on the library that the
  host offers. No state of a tenant survives the process in either case.
- **Limits.** One process can offer 64 programs. A tenant that is shutting down keeps the version it has.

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
  Neither is actor state, and of the operation receipts only
  [that of the promotion](#lost-replies).
- **Saved actors** keep their state, so for them staging also records the version
  that is being tried, as `COHORT+SHA256.record`, until it has left or its
  promotion is recorded. The next process takes back what it saved. See
  [SAVED_ACTORS_V1](SAVED_ACTORS_V1.md).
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
  user can deploy. [Signed images](#signed-images) are the only finer authority,
  and there is no audit log yet.
- The endpoint never listens on a network. From another machine, `atto-deploy`
  forwards the socket through an SSH login of the same user.

## Signed images

A process can be told to take only images that are signed with a key it trusts:

```c
size_t line;
if (atto_deploy_control_trust_v1(control, "/etc/shop/deploy.keys", &line) != ATTO_DEPLOY_OK) stop();
/* then the store, then the cohorts */
```

Programs with general actors take `--actor-control-trust FILE`. The file has one key
per line, `p256 KEY NAME`, as `atto-deploy keygen` prints it, and at most 16 keys.

- **Every image needs a signature** for its digest and this cohort. Without one,
  `stage` answers `INVALID_ARTIFACT` with `ran 0`: no code of the image was loaded
  and the operation ID is still free.
- **After a restart** the signature of the stored image is checked again. If no
  trusted key made it, the built-in version runs and `after_restart` is `host`.
  So a key that is taken out of the file takes its versions with it.
- **No way around it.** A file that cannot be used stops the start of the program,
  and `--actor-control-fd`, which has no signatures, cannot be used with keys.
- **Without trusted keys**, and for [tenants](#tenants), a request with a signature
  is refused (`INVALID_ARGUMENT`) instead of passing unchecked.
- **Only `stage` needs a key.** Whoever can connect can still move traffic, promote,
  abort and roll back versions that were staged.
- **The file must be out of the operator's reach**, or the operator can add a key.
  The same holds for the start options of the program. A file that its group or
  others can write is refused.

The format, and what signatures do not stop, are in atto-common-source
`contracts/v1/hot-deploy/README.md`. P-256 comes from
[micro-ecc](../src/main/cpp/oreslang/runtime/micro-ecc/README.md).

## Protocol

One request per connection. A request is one line of at most 4,096 bytes with
tab-separated fields, starting with `atto-deploy-control/1`:

| Request | Fields after the version |
|---|---|
| Inventory | `inspect` |
| New operation ID | `issue`, cohort |
| Stage | `stage`, cohort, namespace, sequence, epoch, SHA-256 (lower-case hex), absolute path. Then, if wanted, `argument:N`: actors with equal values of their Nth constructor argument, counted from 1, get the version together. And `drain:cancel` or `drain:roll-back`: what happens to actors that are not ready in time. And `signature:HEX`: see [Signed images](#signed-images) |
| Traffic | `traffic`, cohort, namespace, sequence, epoch, basis points (0 to 10000) |
| Promote or abort | `promote` or `abort`, cohort, namespace, sequence, epoch |
| Compare | `compare`, cohort, namespace, sequence, epoch, how many receives, one in how many. Runs the candidate on copies of live messages |
| Restore | `restore`, cohort, namespace, sequence, epoch, how many changes each actor may lose. All actors go back to the stable version and their state from before the upgrade |
| Start a canary | `canary-start`, cohort, namespace, sequence, epoch, basis points of each step (`100,1000,10000`), then `samples,milliseconds,failures`: the first two per step, the last in total. A final `,held` makes it wait after each step |
| Release a held canary | `canary-continue`, cohort, namespace, sequence, epoch of the step |
| Stop a canary | `canary-cancel`, cohort, namespace, sequence |
| Look up a receipt | `receipt`, cohort, namespace, sequence |

The reply starts with `atto-deploy-control/1`, the numeric status and its name
(`AttoDeployStatusV1`). `key<TAB>value` lines follow, and the last line is
`end`. A reply without `end` was cut short and must be treated as lost.

`inspect` shows the version that runs now as `stable`, and the one the next
process would run as `after_restart`. Both are a digest or `host`, the built-in
version. `stable_code` and `candidate_code` are what the compiler says that the
code of this actor type is, and `main_code` the same for the code outside the
actors. They are left out when the process does not know them, as for cohorts of
source actors and tenants. `runtime_code` is the digest of the runtime that the program was
built with, which no image can change. `scripts/runtime-code.sh` prints it for a checkout: it
covers the runtime's sources, both C compilers and the flags of the build, but not the linker.
`unconfirmed_starts` appears when starts have been counted. The reply to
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

`drain cancel` or `drain roll-back` after `candidate` shows what the staged version was
staged with; without the line the process follows its own `--actor-drain-policy`.
`drain_policy 1` at the top says that this endpoint knows the choice, and an older one
refuses the request. Cohorts of source actors and tenants refuse it too. See
[When the time runs out](general-actor-hot-upgrade-v1.md#when-the-time-runs-out).

For general actors, three lines follow `candidate_unhealthy`. `draining` counts the actors
that still finish work of the code they had before; spawned actors only.
`receives_cancelled` and `messages_lost` say what late actors gave up under the policy
`cancel`, since the last `stage` in this process or, before the first, since it started.
The sums are final once `draining` is 0 and no more traffic is moved.

`compare 1` at the top says that this endpoint knows `compare`. After a `compare`, `comparison` shows how many receives have been
compared and how many are wanted (`40/1000`). Each counts under one of `comparison_same`, `comparison_state`,
`comparison_messages`, `comparison_failed` (only the candidate failed) and `comparison_repaired` (only the stable version failed).
`comparison_left_out` counts those that were chosen and could not be compared, and `comparison_field` names the first field that
differed. The lines go away when actors get the candidate or it is dropped. Cohorts of source actors and tenants refuse the
request. See [Comparing two versions](general-actor-hot-upgrade-v1.md#comparing-two-versions).

`restore 1` at the top says that this endpoint knows `restore`. Its receipt has `restored`, the actors that got their state from
before the upgrade, and `carried`, those that had none and went back with their present state. Cohorts of source actors, saved
actors and tenants refuse the request. See
[Until the new code has proven itself](general-actor-hot-upgrade-v1.md#until-the-new-code-has-proven-itself).

`trusted_keys` after `epoch` is the number of keys that may sign images for this
cohort. With 0 no signature is checked or taken. Older endpoints do not have the line.

`member_kind` after `epoch` says what `members` counts, such as `tenant`. Without the line it is actors.

`arguments` before `stable` lists what the constructor of the stable version takes:
`customer:String,number:int`, in order, with the type `int`, `String` or `other`,
or `none`. `atto-deploy` finds the position for `--key-argument customer` there; a
`stage` request always has the position. The line is missing for cohorts of source
actors, and for a program from a compiler that did not write this down
(`atto_source_mail_arguments_v1`).

For a change, `ran 1` means the operation ran, now or earlier (`replayed 1`), and
`result` is its outcome. `ran 0` means nothing ran for this request.

If a cohort refuses a change, `reason` can say why, for a person to read. Go by its name and not by its place. A receipt that
is looked up later may not have it. `error` is something else: the request was malformed, named no cohort or had no valid signature, so no cohort has seen it.

`inspect` prints `unknown` for the traffic share and the images if the host has
changed the routing itself, because the endpoint did not see that change.

## Lost replies

A controller asks for an ID, sends the change under it, and on doubt sends the
identical request again. The change runs at most once, and a resent `stage` does
not load the file again. If no reply ever arrives, look the ID up with `receipt`.
The 32 most recent IDs of each cohort are kept, in memory.

One receipt survives a restart: that of the `promote` or `canary-start` that
made the stored version current. Its ID is in the same record as the version and
is written with it, so a process that dies just after a promote can still say
after its restart whether the promote counted. `receipt` then answers with
`before_restart 1` and without the numbers of actors moved. A `promote` sent
again gets the same answer and runs nothing, and any other request under its ID
is an `OPERATION_CONFLICT`. A canary sent again gets `OUTCOME_UNKNOWN`, because
its steps are not stored; look its ID up instead.

All other old IDs return `OUTCOME_UNKNOWN` after a restart. Staged versions and
shares of traffic are gone with the process, so `inspect` shows all there is.
The next promotion replaces the kept receipt. A host built before this existed
takes a record with an operation for a damaged one: restoring returns
`INVALID_ARTIFACT` and the stored version does not run. After going back to such
a host build, promote the version again.

## Limits

- One process per socket. `atto-deploy` can change several processes with one
  command, also on other machines; the processes do not know about each other.
- Native programs only: cohorts of source actors (`AttoActorCohortV1`), and
  [general actors](general-actor-hot-upgrade-v1.md#with-atto-deploy) compiled by
  atto-source.llvm or atto-source.cranelift. [Tenants](#tenants) from any host of `libtenantvm`.
- If the host runs its own canary through the cohort API, `inspect` does not show
  it and changes return `BUSY`.
- Actor state does not survive a restart, and of the receipts only the last promotion's.
- The store has been tested against killed processes, not power loss.
- A client that stalls keeps others waiting for up to 2 seconds. `poll` itself
  waits that long only for a client that does not read its reply.

## Test

`scripts/test-atto-deploy-signature-v1.sh` checks signatures against the shared vectors.

`tests/atto_deploy_general_actors_v1.mjs` covers general actors with the same
`atto-deploy` binary.

`tests/atto_deploy_release_v1.mjs` covers `atto-deploy release`: a new version of a program whose actor types talk to each
other, in processes under load. `--compiler` names `atto-llvm`, or `attoc-cranelift` with `--emit emit-hosted-nominal-object-v1`.

`tests/general_actor_compare_v1.mjs --deploy PATH` covers `atto-deploy compare`, with the same
two compilers.

`tests/tenant-vm/deploy_test.cpp` covers tenants.

With `ATTO_DEPLOY_CRASH`, `scripts/test-atto-deploy-control-v1.sh` also checks every moment at which the process or the power
can fail while the store is written: a new process must run the version that the last reply promised
([how](https://github.com/atto-lang/atto-deploy.rs/blob/main/docs/STORE_CRASH_CHECK.md)).

`scripts/test-atto-deploy-control-v1.sh` compiles real actors, starts a process
with 48 of them under constant load, and deploys to it with the `atto-deploy`
binary. After every step it checks which code each actor ran, that no message was
lost or repeated, and that actor state was kept. A second program sends malformed
and hostile requests. A third part kills processes with `SIGKILL` and restarts
them on the same store, with crashing versions, damaged files, a store that
cannot be written and a new base build. A fourth changes three processes with one
command while one of them loses replies, hangs or dies. A fifth lets canaries
promote and roll back by themselves. All run at -O0 and -O2 with ASan and UBSan.
