# Hot upgrade of a general actor, v1

A running program can switch one live actor to newly compiled code without
restarting the process, the actor or its supervisor. This works for actors
declared with `receive(ActorMail<T>)` on the shared native runtime, so it is
the same for guests compiled by atto-source.llvm and by atto-source.cranelift.
A program from one compiler can load an actor image from the other.

## What happens to the actor

- It keeps its address, mailbox, message sequence, state and supervisor.
- The switch happens between two messages. Messages that were already queued
  run on the new code.
- A receive that is suspended finishes on the code it began with. Until then
  both versions can be active, and both see the same state.
- `init` and `on_start` do not run again. A later restart after a failure runs
  them from the current code, and the stored state still wins as usual.
- `tear_down` runs from the current code.

## What is refused

The compiler writes the message, `init` and state types of each actor, by name
and in order, into `atto_source_mail_contract_table_v1`. An upgrade needs:

- the same state fields: name, type, order, and `val` or `let`;
- the same `init` parameters, because a restart uses the first arguments again;
- the same message types, down to field and enum variant names;
- the same choice of `serial`.

A type is the same only if its definition is, however deeply it is nested. If
`Money` gains or renames a field, every message or state type that contains it
has changed too, although no type or field name of the actor did.

An image that gives an actor name other message types than a loaded image has
cannot be loaded at all, since references to that actor may pass between them.
A changed state layout needs a migration, which this version does not have.

Every refusal leaves the actor as it was.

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
| `actors` | `actor ID NAME image=N generation=N adopted=N previous=N queued=N` for each, then `ok` |
| `images` | `image ID SHA256 leases=N` for each, then `ok` |
| `load SHA256 PATH` | `ok image=N` |
| `publish ACTOR IMAGE GENERATION` | `ok generation=N` |
| `rollback ACTOR GENERATION` | `ok generation=N` |
| `unload IMAGE` | `ok` |
| `rollout STABLE CANDIDATE SHARE SALT GENERATION TYPE` | `ok generation=N` |
| `rollouts` | `rollout stable=N candidate=N share=N salt=N generation=N TYPE` for each, then `ok` |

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

Requests are handled by the thread that waits for the program to end. An
upgrade adds no thread and does not block a carrier.

## Not in this version

- Without a rollout, a new actor starts on the code of whoever spawns it.
- Buckets use the actor's address, not a business key such as a tenant.
- Receipts and the canary controller exist only for the older actor profile.
- State migration.

## Tests

`node tests/general_actor_upgrade_v1.mjs --compiler PATH` builds the programs
in `tests/fixtures/general-actor-upgrade-v1` and runs every rule above.
