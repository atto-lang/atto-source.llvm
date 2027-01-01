# Hot upgrade of a general actor, v1

A running program can switch one live actor to newly compiled code without
restarting the process, the actor or its supervisor. This works for actors
declared with `receive(ActorMail<T>)` on the shared native runtime, so it is
the same for guests compiled by atto-source.llvm and by atto-source.cranelift.
A program from one compiler can load an actor image from the other.

## What happens to the actor

- It keeps its address, mailbox, message sequence, state and supervisor.
- The switch happens between two messages. Messages that were already queued
  run on the new code, unless it cannot read them (see "Other messages").
- Arrays and column stores in the state stay where they are; nothing is copied.
- A receive that is suspended finishes on the code it began with. If the state
  fields are the same, new messages meanwhile run on the new code and both see
  the same state. If not, new messages wait.
- `init` and `on_start` do not run again. A later restart after a failure runs
  them from the current code, and the stored state still wins as usual.
- `tear_down` runs from the current code.

## What is refused

The compiler writes the message and `init` types of each actor, by name and in
order, into `atto_source_mail_contract_table_v1`. An upgrade needs:

- the same `init` parameters, because a restart uses the first arguments again;
- the same choice of `serial`;
- a way from the old state fields to the new ones, as described below.

A type is the same only if its definition is, however deeply it is nested. If
`Money` gains or renames a field, every message or state type that contains it
has changed too, although no type or field name of the actor did.

Every refusal leaves the actor as it was.

## Other messages

Both versions can read a message if its type is the same. For an enum message,
only the variant that was sent counts: if the other version has a variant with
the same name and payload, in an enum of the same name, it is the same message.
Its position in the enum does not matter. So variants can be added, removed and
moved.

Every accepted message is handled, in order. If the new version cannot read a
queued message, the actor stays on the old code up to and including the last
such message. Then it switches, and the messages behind it run on the new code.
This takes its time from the same `--actor-drain-ms` as the drain below. If the
time runs out, the actor keeps its old code and all its mail, and `actors` shows
`failed=GENERATION`.

A send is checked when it is made:

| The message can be read by | `send` returns |
| --- | --- |
| the code it runs and the code it is switching to | `Ok` |
| not the code it is switching to | `Err`, `Closed` |
| only the code it is switching to | `Err`, `Full`: try again after the switch |

An actor's messages and the code that sends them can change in different images.
Until both are upgraded, some sends are refused this way.

## Other state fields

Fields are compared by name and type. Their order, and `val` or `let`, do not
matter. When the fields differ, the runtime uses the first of these that fits:

1. an `upgrade from (...)` block of the new version that lists the old fields;
2. a `downgrade to (...)` block of the old version that lists the new fields;
3. nothing, if every old field still exists and every new one has a literal
   that no start hook replaces.

```atto
define actor Store as
  let String label = "";
  let int total = 0;

  upgrade from (String title, int count) as |old, s| -> {
    s.label = old.title;
    s.total = old.count * 10;
  }
  downgrade to (String title, int count) as |cur, s| -> {
    s.title = cur.label;
    s.count = Integer.div_trunc(cur.total, 10);
  }
```

The compiler refuses a block that loses an old field without `drop!`, leaves a
new one without a value, or calls anything. The rules are in atto-spec,
`proposals/actor-upgrade-from-syntax-v1.md`. An enum whose cases changed is
another type, so a field of that type cannot be carried or read by a block.

The actor changes in this order (atto-spec chapter 27, section 3):

1. **Drain.** It starts no new receive. Suspended ones finish on the old code,
   and messages wait in the mailbox.
2. **Copy.** The block builds the new state in a second heap. The old state
   does not change.
3. **Switch.** Code and state change together, and messages continue.

If a block fails, for example on an overflow, that actor keeps its old code and
its old state. The same happens if the suspended receives take longer than
`--actor-drain-ms N` (30000 if not given). `actors` then shows
`failed=GENERATION` for it and the program writes a line to standard error. The
operator can publish again. A failed actor still uses its old image, so that
image cannot be unloaded.

## Using it

```sh
# The program must be linked for upgrades. Other programs contain no loader.
ATTO_ACTOR_UPGRADE=1 scripts/build-native-source-cli.sh v1.o out
scripts/build-actor-image.sh v2.o v2.image
```

The parent process passes one end of a local stream socket to the program with
`--actor-control-fd N`. Whoever holds the other end is the operator; there is
no path or port to connect to, and guest code cannot reach the socket.

| Request | Answer |
| --- | --- |
| `actors` | `actor ID NAME image=N generation=N adopted=N previous=N queued=N` for each, then `ok`; `failed=N` and `stopping` follow where they apply |
| `images` | `image ID SHA256 leases=N` for each, then `ok` |
| `load SHA256 PATH` | `ok image=N` |
| `publish ACTOR IMAGE GENERATION` | `ok generation=N` |
| `rollback ACTOR GENERATION` | `ok generation=N` |
| `unload IMAGE` | `ok` |
| `rollout STABLE CANDIDATE SHARE SALT GENERATION TYPE` | `ok generation=N` |
| `rollouts` | `rollout stable=N candidate=N share=N salt=N generation=N TYPE` for each, then `ok` |
| `progress TYPE` | `ok generation=N moved=N waiting=N failed=N other=N` |
| `canary STABLE CANDIDATE SHARES SAMPLES MILLISECONDS FAILURES SALT GENERATION TYPE` | `ok generation=N` |
| `canary-cancel TYPE` | `ok generation=N` |
| `canaries` | `canary phase=P step=N/N share=N samples=N failures=N stable=N candidate=N generation=N TYPE` for each, then `ok` |

`GENERATION` is the value the operator last saw. If the actor has changed since,
the request is refused with `STALE_GENERATION`. `ok` means that the change is
recorded; the actor has taken it up once `adopted` equals `generation`. Other
answers are `error CODE NAME`, listed in `AttoSourceActorUpgradeV1.h`.

The program loads exactly the bytes whose SHA-256 was given. An image is
trusted native code: the digest proves which image it is, not that it is safe.

An image stays loaded while an actor, a published change or a suspended receive
uses it, and `unload` answers `BUSY` until then. After a rollback, `rollback`
is refused until something is published again, so it cannot bring back the
version that was just rejected.

## Rolling out a type

`publish` moves one actor. `rollout` decides the code of every actor of one
type, both the live ones and those created later. `SHARE` of 10000 actors get
the candidate image and the others the stable one. The choice uses the shared
`deploy_route` bucket of `SALT` and the actor's address, so an actor keeps its
place while the share grows.

```text
rollout 1 2 500 7 0 Counter        5% of the counters on image 2
rollout 1 2 5000 7 1 Counter       half; nobody moves back
rollout 1 2 0 7 2 Counter          abort
rollout 2 2 0 7 3 Counter          promote: image 2 is the stable code
```

The program itself is image 1. `GENERATION` counts the rollouts of that type
and starts at 0. Either every live actor of the type can take the images, or
nothing changes. A rollout keeps its images loaded until the next one names
others.

A candidate with other state fields also needs the way back for any share from
1 to 9999. Without it the answer is `ROLLBACK_UNAVAILABLE`; only a rollout to
all 10000 can go one way. Actors created during a rollout start on their image
with its own state, so no block runs for them.

A block can still fail on the data of one actor. The others are not affected, so
`ok` does not mean that every actor has moved. `progress` counts the live actors
of the type in its current rollout: `moved` are on the image that the rollout
gives them, `waiting` have not switched yet, `failed` stayed on their old code,
and `other` were moved elsewhere by a `publish` or `rollback` of their own.

## Automatic canary

`canary` raises the share by itself while the candidate stays healthy, and takes
the candidate back from every actor when it does not.

```text
canary 1 2 100,1000,5000,10000 500 120000 0 7 0 Counter
```

This tries image 2 on 1%, 10%, 50% and then all counters. Each step needs 500
completed receives on the new code within two minutes, and no failure at all.

- A step passes when the candidate has completed `SAMPLES` receives since the
  step began. Receives that still ran on the old code do not count.
- Failures count over the whole canary: failed receives, failed start and
  `tear_down` hooks, and migrations that left an actor on its old code. More
  than `FAILURES` of them end the canary.
- A step that has not passed after `MILLISECONDS` also ends it. Silence is not
  health. The exception is a step that routes no live actor: it is passed over.
- The way back must exist from the start, or the answer is
  `ROLLBACK_UNAVAILABLE`.
- The canary runs inside the program, so it goes on if the operator disconnects.
- `rollout` for the same type overrules a running canary, which then shows
  `phase=superseded`. A second `canary` for the type is refused with `BUSY`.

The phases are `running`, `rolling-back`, `promoted`, `rolled-back` and
`superseded`. After `promoted`, every actor of the type is routed to the
candidate. Name it as the stable image with `rollout 2 2 0 7 GENERATION Counter`
to release the old one.

The decision is `canary_decide` in atto-common-source
`stdlib/core/canary_control.atto`, which every backend shares. The candidate is
checked every 10 milliseconds, so a few more messages can reach it between a
failure and the way back.

Requests are handled by the thread that waits for the program to end. An
upgrade adds no thread and does not block a carrier.

## With `atto deploy`

The requests above suit a parent process that holds the socket. An operator can
use the `atto-deploy` command of
[atto-deploy.rs](https://github.com/atto-lang/atto-deploy.rs) instead:

```sh
out/native-cli --actor-control-socket /run/shop/deploy/ctl.sock --actor-store /var/lib/shop/deploy --

export ATTO_DEPLOY_SOCKET=/run/shop/deploy/ctl.sock
atto-deploy stage   --cohort Counter --image v2.image --sha256 "$DIGEST"
atto-deploy canary  --cohort Counter --steps 1,10,50,100 --samples 500 --step-timeout 120
atto-deploy inspect
```

The command can also build the image. It needs the compiler and a clang that
links the image:

```sh
export ATTO_LLVM=/opt/atto/bin/atto-llvm CLANG=clang-22
atto-deploy stage --cohort Counter --source v2.atto --compiler atto-llvm
```

With `--compiler atto-cranelift` it runs `$ATTO_CRANELIFT`. Either compiler will
do, also for a program that the other one compiled. `canary` takes the same
options, and then builds, stages and tries the version in one command.

Every actor type of the program is one cohort, named like the type. It consists
of the live actors and of those that are created later. The commands, the
protocol, who may connect and the rules of the store are in
[ATTO_DEPLOY_CONTROL_V1.md](ATTO_DEPLOY_CONTROL_V1.md). For general actors:

- **Who tries a version first** follows from the version's digest and the
  actor's address. Another version is tried by other actors. To move all actors
  of a customer together, see [below](#rollout-by-customer).
- **Unhealthy** actors in `inspect` are those with a failed receive since they
  last changed code, and those that stayed on other code than they should run.
  `promote` tries the latter once more.
- **A canary** always needs the way back, also with the single step 100.
- **After a restart** the actors of a type start on its promoted version. That
  includes a type whose first actor is created much later. The store belongs to
  one build of the program, known by the SHA-256 of its file; another build
  drops what was deployed to the earlier one.
- **A start counts as good** once the program has run for `--actor-confirm-ms`
  (10000 if not given) or has returned 0. After three starts that were not good,
  the program's own version runs.
- A program takes either `--actor-control-socket` or `--actor-control-fd`.
- At most 64 types can be deployed to. Others are named on standard error.

### Rollout by customer

If the constructor of an actor takes what it belongs to, a version can be tried
by customers instead of by single actors:

```atto
define actor Cart as
  init(String customer, int number): void using state.write { ... }
```

```sh
atto-deploy stage   --cohort Cart --image v2.image --sha256 "$DIGEST" --key-argument 1
atto-deploy traffic --cohort Cart --percent 5
```

Now 5 percent of the customers have the new version, each with all of their
carts. `--key-argument 1` names the first argument of the constructor. The choice
holds until the version is promoted or dropped, also for a canary.

- **Same customers everywhere.** Every process chooses the same customers. So do
  other actor types that are deployed from the same image with the same
  percentage and a key of the same type.
- **The argument** is an `int` or a `String`. Any other type, or a position that
  the constructor does not have, gives `INVALID_ARGUMENT`. The program needs no
  change and no new build.
- **The value is the one that the actor was first started with.** What the actor
  later writes to its state does not move it. Restarts and upgrades keep it.
- **A reserved actor** (`ActorSlot`) belongs to nobody until it is spawned. Until
  then it has the old version, except at 100 percent.
- **The move** is decided for all actors of a customer at once, but each of them
  changes code before its next message. For a moment one may still finish a
  message on the old version while another already runs the new one.
- A percentage is of customers. One with very many actors moves all at once.

The keys are defined in atto-common-source `contracts/v1/hot-deploy`. The
`--actor-control-fd` protocol always chooses by address.

## Not in this version

- Without a rollout, a new actor starts on the code of whoever spawns it.
- A rollout key is one constructor argument, named by its position and not by its
  name. Two arguments cannot be combined.
- Operation receipts exist only with `atto deploy`.
- A canary does not survive a restart of its process.
- Mail cannot be migrated: the message types must stay the same.

## Tests

`node tests/general_actor_upgrade_v1.mjs --compiler PATH` builds the programs
in `tests/fixtures/general-actor-upgrade-v1` and runs every rule above.
