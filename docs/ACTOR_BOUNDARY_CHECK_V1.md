# Checking actors against the supervisor state machines

`ATTO_ACTOR_BOUNDARY=1 scripts/build-native-source-cli.sh OBJECT DIRECTORY` builds a
program that checks the life of its general actors while it runs. The rules are the
[shared state machines](https://github.com/atto-lang/atto-common-source/tree/main/contracts/v1/supervisor-boundary)
of a supervisor and its child: when an actor starts, takes messages, waits, stops, fails,
restarts and changes its code. At the first step that they do not allow, the program
says what happened and aborts:

```text
atto: actor Bank: `switch_ok` cannot happen here: child=live.upgrading.draining.suspended slot=present.running.upgrading open=1
atto: before that: slot.spawn init_ok slot.ready mail suspend slot.promote upgrade
```

The check is for tests, and any other program contains none of it. It decides nothing.

Whether an actor is there, starts, runs, fails or is over comes from the same table in every
program (`src/main/cpp/oreslang/runtime/AttoSourceActorLifeV1.inc`). The runtime only tells
the states apart that it decides by, so all of `live` is one state there. The check also follows
the turns and changes of code inside it, and the two have to agree.

The runtime is the supervisor of these actors, so:

| In the machines | In the runtime |
|---|---|
| `stop` of the child | `stop!`, or the end of the actor that spawned it. Mail that it has is still handled, and a failure meanwhile restarts it |
| `stop` of the slot | the program ends, or the reserved actor is given up. It does not restart |
| `mail` | a receive begins |
| `suspend`, `resume` | a receive waits and goes on. Output that the source did not await is part of the turn |
| `promote`, `upgrade` | the route leads to other code, and the mail that only the present code can read is handled, or the time for that is over |
| `failed` with `budget` | the actor restarts, or goes back to what it was before an upgrade |
| `failed` with `exhausted` | the program fails |

Turns that an actor still has while it stops or after a failure count as settling what it
owns. Saved actors and the copies of a comparison are not checked.

`src/main/cpp/oreslang/runtime/AttoSupervisorBoundaryV1.h` is generated, and CI compares it
with the shared table:

```sh
cargo run --release --manifest-path tools/supervisor-boundary/Cargo.toml -- \
  --c contracts/v1/supervisor-boundary/boundary-machine-v1.tsv   # in atto-common-source
```

With `ATTO_BOUNDARY_RULES=FILE` a program adds the rules that it went through to that file
when it ends.

`tests/actor_boundary_v1.mjs` goes through what the other suites leave out: an actor that
fails or stops while new code waits for it, and a stop during the start.
