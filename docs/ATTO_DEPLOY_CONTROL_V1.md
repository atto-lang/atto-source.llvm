# Control endpoint for `atto deploy` v1

A running Atto process can open a Unix socket through which a separate
controller changes the code of its live actors. The controller is the
`atto-deploy` command in [atto-deploy.rs](https://github.com/atto-lang/atto-deploy.rs).
No process is started or stopped.

The endpoint (`runtime/AttoDeployControlV1.{h,c}`) adds no deployment rules. It
passes requests to the cohort API described in
[ATTO_ACTOR_HOT_DEPLOY_V1.md](ATTO_ACTOR_HOT_DEPLOY_V1.md).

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

## Who may connect

- The socket's directory must belong to the process's user and give no access to
  group or others. Otherwise open fails.
- Each connection must come from the same user (`SO_PEERCRED` or `getpeereid`).
- Staging loads code into the process, so anyone who can run programs as that
  user can deploy. There is no finer authority, remote access or audit log yet.

## Protocol

One request per connection. A request is one line of at most 4,096 bytes with
tab-separated fields, starting with `atto-deploy-control/1`:

| Request | Fields after the version |
|---|---|
| Inventory | `inspect` |
| New operation ID | `issue`, cohort |
| Stage | `stage`, cohort, namespace, sequence, epoch, SHA-256 (lower-case hex), absolute path |
| Traffic | `traffic`, cohort, namespace, sequence, epoch, basis points (0 to 10000) |
| Promote or abort | `promote` or `abort`, cohort, namespace, sequence, epoch |
| Look up a receipt | `receipt`, cohort, namespace, sequence |

The reply starts with `atto-deploy-control/1`, the numeric status and its name
(`AttoDeployStatusV1`). `key<TAB>value` lines follow, and the last line is
`end`. A reply without `end` was cut short and must be treated as lost.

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

- One process. A rollout over several processes is the controller's job and is
  not implemented.
- LLVM only, for cohorts of source actors (`AttoActorCohortV1`). The
  general-actor runtime is not connected.
- The automatic canary controller is not reachable through the endpoint. While
  the host runs one, manual changes return `BUSY`.
- Nothing survives a restart: a restarted process runs the code it was built
  with, not the promoted version.
- A client that stalls holds the endpoint for up to 2 seconds in each direction.

## Test

`scripts/test-atto-deploy-control-v1.sh` compiles real actors, starts a process
with 48 of them under constant load, and deploys to it with the `atto-deploy`
binary. After every step it checks which code each actor ran, that no message was
lost or repeated, and that actor state was kept. A second program sends malformed
and hostile requests. Both run at -O0 and -O2 with ASan and UBSan.
