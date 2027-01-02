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
- `init` and `on_start` do not run again. A later restart after a failure
  keeps the stored state, skips `init` and runs `on_start` from the current code.
- Arrays and column stores in the state stay where they are, unless [other fields of the
  state change](#arrays). A copy is kept until [the new code has proven itself](#until-the-new-code-has-proven-itself).
- A receive that is suspended finishes on the code it began with. The switch waits
  for it and for its tasks, and so do new messages: old and new code never take turns
  on one actor (atto-spec chapter 27, rule 13). A slow receive can therefore hold up
  the actor until [the time runs out](#when-the-time-runs-out).
- `tear_down` runs from the current code.

### How long a message waits

`tests/general_actor_upgrade_pause_v1.mjs` sends messages to a live actor one at a time while it is upgraded again and
again. This is how much longer the first message of the new code took than an ordinary one. Each number is the middle one of
several runs, and each run takes the median of 300 upgrades. Measured on 2027-01-01 with programs from atto-source.llvm.

| Upgrade | Apple M4 Max | Linux, AMD EPYC 9V74 | Linux, Arm Neoverse-N2 |
|---|---|---|---|
| New code, same state | 0.06 ms | 0.08 ms | 0.08 ms |
| Migration, 4 bytes of text | 0.06 ms | 0.25 ms | 0.27 ms |
| Migration that copies 1 MiB of text | 0.11 ms | 1.1 ms | 0.9 ms |
| Migration that copies 8 MiB of text | 2.5 ms | 12 ms | 8.4 ms |

The Linux machines were GitHub runners with 4 virtual CPUs. The Mac was running other work too. An ordinary message took
0.2 to 0.35 ms, most of it in the pipes between the two programs. A pause that is much shorter than that cannot be seen here.

Programs from atto-source.cranelift use the same runtime. On the Mac they took as long in an earlier measurement, except for
8 MiB of text: 2.9 ms instead of 1.4 to 2 ms.

The actor had no suspended receive. If it has one, new messages also wait until that receive ends or the time runs out.

Keeping [the state from before the upgrade](#until-the-new-code-has-proven-itself) is part of the pause, and it takes longer the more text there is.
In alternating runs on the same Mac with and without it, 8 MiB of text made a migration about 1 to 2 ms longer, and new
code for the same state 0.1 to 0.3 ms. With 1 MiB or less there was no clear difference. This has not been measured on
Linux. The numbers above are for upgrades in both directions together. The script now reports the way there and the way back
apart, because with a kept state the way back often only restores it, which is faster. In two runs on Linux x86-64 on
2027-01-02, the first message after a migration with 8 MiB of text took 12 ms on the way there and 4.5 to 5.2 ms on the way
back. With 1 MiB it was 1.5 ms and 0.6 to 0.7 ms. An ordinary message took 0.2 to 0.3 ms.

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
`failed=GENERATION`. With [another policy](#when-the-time-runs-out) it loses that
mail and changes.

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
  state { let String label = ""; let int total = 0; }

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

### Arrays

An `Array<T>` or `InvertedArray<T>` field is carried whole, with its elements or
columns. As for other fields, no block is needed if its name and type stay the same. A
new array field starts without elements, unless `init`, `on_start` or a method they call
uses that field. Then a block has to say what becomes of it.

A block can do this with an array:

```atto
  upgrade from (Array<String> words, InvertedArray<Item> items, Array<int> old_ids) as |old, s| -> {
    s.texts = take! old.words;       // moves the elements to another field
    s.backup = copy! old.items;      // copies them, and `items` can still be carried
    s.ids = new Array<int>();        // starts without elements
    drop! old.old_ids;
  }
```

- A block cannot read single elements or the size of an array.
- `InvertedArray<Item>` is another type once `Item` gains, loses or renames a field. Such
  an array cannot be carried yet, only dropped.
- The elements are copied into the second heap, so an upgrade that changes the fields of a
  large state needs room for both, and takes longer.


The actor changes in this order (atto-spec chapter 27, section 3):

1. **Drain.** As in every upgrade, it starts no new receive. Suspended ones finish on
   the old code, and messages wait in the mailbox.
2. **Copy.** The block builds the new state in a second heap. The old state
   does not change.
3. **Switch.** Code and state change together, and messages continue.

If a block fails, for example on an overflow, that actor keeps its old code and
its old state. The same happens if the suspended receives take longer than
`--actor-drain-ms N` (30000 if not given). `actors` then shows
`failed=GENERATION` for it and the program writes a line to standard error. The
operator can publish again. A failed actor still uses its old image, so that
image cannot be unloaded.

## Until the new code has proven itself

The program checks that a block runs, not that it computes the right state. So when
an actor changes its code, it keeps the state that it had until then, as a copy
outside its heap. The upgrade is *on trial*, and the actor can go back to exactly
that state and that code (atto-spec chapter 27, section 3.5).

| What happens during the trial | What the actor gets |
| --- | --- |
| It goes back before its state has changed | Its old code and its old state, exactly. No block runs. |
| It goes back later | Its old code. The present state is carried back by a block or by field names, so the work since the upgrade is not lost. |
| That fails, after `rollback`, `publish` or `rollout` | It keeps the newer code and shows `failed=GENERATION`. `restore` goes back anyway. |
| That fails, in a canary with more failures than allowed | Its old code and its old state. What is lost is reported. |
| The new code fails for the fourth time in ten seconds, or its `on_start` fails | It goes back by itself instead of ending, in the same two steps. |
| The same, but you have published a third version by then | It takes up that version with its present state, and the trial goes on. Only then is mail lost that the third version cannot read, and the loss is reported. If its state cannot migrate to it, the failed code starts once more with all its mail, and the actor goes back when it fails again within the ten seconds. |

A line on standard error says that an actor went back because its code failed, or that
changes of its state are lost by going back:

```text
actor Store went back to its code and state from before the upgrade, and 7 later changes of its state are lost
```

A change is a turn that left another state behind: a receive, or its part up to a
suspension. Messages that were sent in the meantime are not called back.

To give all actors of a type the state from before the upgrade, say how many changes
each of them may lose:

```text
atto-deploy rollback --cohort Counter --lose-changes 20
```

- If one actor has changed its state more often, none goes back (`ROLLBACK_UNAVAILABLE`).
  The same holds if one without an earlier state, such as an actor that was created after
  the upgrade, cannot carry its present state back.
- `BUSY` means that an actor is changing its code right now, or that a canary runs. End
  the canary with a plain `rollback` first.
- It also works after a plain `rollback`, until the old code has proven itself.
- An actor can make more changes between the check and its next message. It then goes back
  with its present state, or stays on the newer code if that fails.

`actors` shows `kept=IMAGE changes=N` while a state is kept. The trial ends, and the
state is released, when one of these is true:

- The code has completed `--actor-trial-receives N` receives (100 if not given) since it
  last failed, and `--actor-trial-ms N` (60000) have passed. An actor without mail stays
  on trial. With 0 for both, nothing is kept.
- The operator sends `accept`, or promotes the image with `rollout`. From then on a
  `rollback` only works if the new version declares a way back.
- All actors together have used more than 7/8 of `--actor-heaps-total-bytes`.
- There was no room for the copy in the first place. The upgrade goes on without it.

The last two are reported on standard error. A second upgrade during a trial does not
replace what is kept: that stays the state of the last code that had proven itself. An
actor whose changes were carried back also keeps it until the old code has proven itself
again, because a block can carry a wrong state back as well.

The kept state counts against `--actor-heaps-total-bytes`, and its image stays loaded.
An actor that goes back by itself loses the mail that its old code cannot read. That
is reported too. If the old code then fails for good as well, the actor ends.

Arrays are kept like other fields. A wrong state that never makes an actor fail is not
noticed by the program; only someone who looks at the results can send `rollback` or
`restore`.

## When the time runs out

Whoever upgrades chooses what happens then (atto-spec chapter 27, rule 12): for one
deploy with `atto-deploy stage --drain-policy`, and for everything else with the program's
`--actor-drain-policy`:

| Policy | After `--actor-drain-ms` |
| --- | --- |
| `roll-back`, if neither is given | The actor keeps its old code, its receives and its mail. |
| `cancel` | The actor gives up what holds it back, and then changes. |

`cancel` does this:

- **Receives** are cancelled. Each runs its `defer` and `finally` blocks on the old
  code, and its tasks end with it. What a cleanup writes to the state moves along.
- **Old mail** that only the old code can read is lost when the actor switches, although
  its `send` returned `Ok`. Mail that the new code can read stays, in order.
- The program writes a line to standard error when it cancels receives, and one when it
  switches without some messages:
  `actor Store changes its code late: receives cancelled=1 messages lost=0`.
  `atto-deploy inspect` adds these up for a deploy: `receives_cancelled` and `messages_lost`.

The cleanup gets `--actor-drain-ms` once more. If it takes longer, the actor keeps
its old code after all, and `actors` shows `failed=GENERATION`. It then also keeps all of
its mail, and so it does if the migration fails. Cancelled receives do not come back. An
actor whose start hook still runs is not cancelled.

The policy of a deploy holds from `stage` until the version is promoted or dropped, for
every actor that it moves: to the new version and also back. An actor that still waits
when the version is promoted keeps the policy it was moved with.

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
| `actors` | `actor ID NAME image=N generation=N adopted=N previous=N queued=N` for each, then `ok`; `failed=N`, `kept=IMAGE changes=N` and `stopping` follow where they apply |
| `images` | `image ID SHA256 leases=N` for each, then `ok` |
| `load SHA256 PATH` | `ok image=N` |
| `publish ACTOR IMAGE GENERATION` | `ok generation=N` |
| `rollback ACTOR GENERATION` | `ok generation=N` |
| `restore ACTOR GENERATION CHANGES` | `ok generation=N`: back to the kept code and state, at the cost of at most `CHANGES` changes |
| `accept ACTOR GENERATION` | `ok`: ends the trial |
| `unload IMAGE` | `ok` |
| `rollout STABLE CANDIDATE SHARE SALT GENERATION TYPE` | `ok generation=N` |
| `compare IMAGE RECEIVES EVERY TYPE` | `ok`; see [Comparing two versions](#comparing-two-versions) |
| `compare-stop TYPE` | `ok` |
| `comparisons` | `comparison candidate=N wanted=N compared=N same=N state=N messages=N failed=N repaired=N left_out=N TYPE` for each, then `ok` |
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

An image stays loaded while an actor, a published change, a suspended receive or a
state from before an upgrade uses it, and `unload` answers `BUSY` until then. After
`accept` or a promotion, an actor lets go of that state in its next turn, so ask again
if `unload` is refused directly after it. After a rollback, `rollback`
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

With `--actor-control-service shop` instead of `--actor-control-socket`, nobody has
to know the path. `atto-deploy inspect --service shop` finds all running processes
of the service, also on [other machines](ATTO_DEPLOY_CONTROL_V1.md#found-by-service-name).

The command can also build the image. It needs the compiler and a clang that
links the image:

```sh
export ATTO_LLVM=/opt/atto/bin/atto-llvm CLANG=clang-22
atto-deploy stage --cohort Counter --source v2.atto --compiler atto-llvm
```

With `--compiler atto-cranelift` it runs `$ATTO_CRANELIFT`. Either compiler will
do, also for a program that the other one compiled. `canary` takes the same
options, and then builds, stages and tries the version in one command.

To see which types a new source changes, compare it with what runs:

```sh
atto-deploy changed --source v2.atto --compiler atto-llvm
```

The compiler writes a SHA-256 for the code of each type into programs and images
(`atto_source_mail_code_v1`). It covers everything that the code can reach, as
generated and before it is optimized. `inspect` shows it as `stable_code`, and
`atto-llvm --print-actor-code-v1 v2.atto` prints it for a source. Use the compiler
that compiled the process, in the same version: another one may generate other
code, and then the types count as changed. So does a type whose process does not
tell. With `--from v1.atto` the command compares two sources
([details](https://github.com/atto-lang/atto-deploy.rs/blob/main/docs/CLI_REFERENCE.md#which-actors-changed)).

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
- **Only signed versions** are taken with `--actor-control-trust FILE`: see
  [Signed images](ATTO_DEPLOY_CONTROL_V1.md#signed-images).
- A program takes one of `--actor-control-service`, `--actor-control-socket` and
  `--actor-control-fd`.
- At most 64 types can be deployed to. Others are named on standard error.

### Rollout by customer

If the constructor of an actor takes what it belongs to, a version can be tried
by customers instead of by single actors:

```atto
define actor Cart as
  init(String customer, int number): void using state.write { ... }
```

```sh
atto-deploy stage   --cohort Cart --image v2.image --sha256 "$DIGEST" --key-argument customer
atto-deploy traffic --cohort Cart --percent 5
```

Now 5 percent of the customers have the new version, each with all of their
carts. `customer` is an argument of the constructor. The choice
holds until the version is promoted or dropped, also for a canary.

- **Same customers everywhere.** Every process chooses the same customers. So do
  other actor types that are deployed from the same image with the same
  percentage and a key of the same type.
- **The name** is the one in the version that runs now. `inspect` lists them:
  `arguments customer:String,number:int`. A new version may rename an argument;
  it still fits. The position works as well: `--key-argument 1`. A program from an
  older compiler does not contain the names and shows no such line.
- **The argument** is an `int` or a `String`. Any other type, or a position that
  the constructor does not have, gives `INVALID_ARGUMENT`. The program needs no
  change and no new build.
- **The value is the one that the actor was first started with.** What the actor
  later writes to its state does not move it. Restarts and upgrades keep it.
- **A reserved actor** (`ActorSlot`) belongs to nobody until it is spawned. Until
  then it has the old version, except at 100 percent.
  Mail that it got before and that its new version cannot read is handled first.
- **The move** is decided for all actors of a customer at once, but each of them
  changes code before its next message. For a moment one may still finish a
  message on the old version while another already runs the new one.
- A percentage is of customers. One with very many actors moves all at once.

The keys are defined in atto-common-source `contracts/v1/hot-deploy`. The
`--actor-control-fd` protocol always chooses by address.

## Comparing two versions

Before any actor changes, a loaded version can run on copies of the messages that arrive
(atto-spec, `proposals/actor-version-comparison-v1.md`).

- **How.** For a chosen receive, the state before it and the message are copied. When the running version has ended the
  receive and its messages are on their way, a hidden copy of the actor runs the new version on both, on the same lane.
  State fields that differ are migrated first, as in an upgrade.
- **What is compared.** Whether it failed, then the messages it sent, then its state. Only the first difference counts.
  The next comparison starts from the state of the real actor again.
- **Nothing leaves the copy.** Its sends and output are dropped, and its failures are not reported or counted.
- **What is refused.** A receive that reaches anything else outside its actor, such as a file, a timer or a new actor. The
  compiler writes the first such operation into `atto_source_mail_outside_v1`, and a version without that table is refused
  too. So is state with arrays.
- **What is left out.** A receive of the running version that waits, is cancelled or has a send refused, and a message that
  the new version cannot read. A receive that runs while another one of the actor waits is not chosen, and neither is one of
  an actor whose mailbox is more than half full.
- **Cost.** The actor handles its next message only after both versions are done. A new version that never ends a receive
  stops the actor, as it would after an upgrade.

The code is in `AttoSourceActorCompareV1.inc`.

## Not in this version

- Without a rollout, a new actor starts on the code of whoever spawns it.
- A rollout key is one constructor argument, named by its position and not by its
  name. Two arguments cannot be combined.
- Operation receipts exist only with `atto deploy`.
- A canary does not survive a restart of its process.
- Mail has no migration blocks. What the new version cannot read is handled by the
  old one first.

## Tests

`node tests/general_actor_upgrade_v1.mjs --compiler PATH` builds the programs
in `tests/fixtures/general-actor-upgrade-v1` and runs every rule above.

`node tests/general_actor_compare_v1.mjs --compiler PATH` compares versions that differ in one way each. `--deploy PATH` adds the
scenarios with `atto-deploy`.

`node tests/general_actor_upgrade_trial_v1.mjs --compiler PATH` takes upgrades back in
every way described under "Until the new code has proven itself".

`node tests/general_actor_upgrade_rules_v1.mjs --compiler PATH --common PATH` compares
what a waiting actor does with the shared rules `upgrade_wait` and `upgrade_send` of
atto-common-source. `--common` is a checkout of that repository.
