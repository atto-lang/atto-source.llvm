# Actor events v1

A program with general actors (`receive(ActorMail<T>)`) can write down what its
actors did: who was spawned, which message went where, what failed, and what was
restarted. AttoDebugger reads the file. It works the same for guests of
atto-source.llvm and atto-source.cranelift, because the shared native runtime
records the events. No JIT is involved.

## Use

```
ATTO_ACTOR_EVENTS=1 scripts/build-native-source-cli.sh GUEST.o OUT
OUT/native-cli --actor-events NEW_FILE --
```

Without `ATTO_ACTOR_EVENTS=1` the program contains no part of this, and refuses
the option. With it, but without the option, each event costs one comparison.

`NEW_FILE` must not exist. It is created before the guest starts, readable only
by its owner, and written after the last actor has ended. The file has no
message contents.

## Events

| Kind | Recorded by | When |
| --- | --- | --- |
| `spawn` | the creator | the actor is accepted |
| `send` | the sender | the message is in the mailbox |
| `mailbox_pressure` | the sender | the mailbox was full and refused the message |
| `receive` | the receiver | its turn with this message starts |
| `panic_notice` | the actor, or `main` | a turn or a hook failed, or `main` did |
| `catch` | the actor, or `main` | it went on from a failure, in a `catch` or after `trap!` |
| `suspend` | the actor, or `main` | a receive, a hook or `main` starts to wait |
| `resume` | the actor, or `main` | it goes on |
| `restart` | the actor | it continues as a new incarnation |
| `stop` | the actor | it ended, by itself or after a failure |
| `cancel` | the actor | it was ended from outside |

- A `send` is recorded when the sender's step commits: at an `await`, and at the
  end of the turn. What a failed step sent was never delivered, so it has no event.
- `panic_notice` says why, and in which statement, if the guest was compiled for
  debugging (below). Otherwise it does not: the runtime cannot tell an uncaught
  `throw` or `raise` from `panic!` or a checked failure such as an overflow.
- Only a guest that was compiled for debugging says what it caught. A failure that
  was caught and then thrown again is a `catch`, and later a `panic_notice` of the
  statement that threw it again. A `catch` whose type does not match is none.
- A receive that waits and continues has one `receive`. An `await` whose result is
  there already does not wait, and neither does code that only writes output. A
  wait that was given up has no `resume`, for example because its actor ended. One
  that goes on only to run its cleanup has one.
- There are no events for tasks that wait, for the end of a turn, or for hooks that
  succeed.

## File

Tab-separated lines:

```
atto-actor-events-v5
image  ID  SHA256  SITES
actor  ID  NAME  KEPT  DROPPED
event  SEQUENCE  ACTOR  INCARNATION  IMAGE  KIND  PEER  MAIL  SITE  REASON  ORIGIN
end  EVENTS
```

- Actor 0 is `main` and everything else that is no general actor.
- `SEQUENCE` counts all events of the program from 0. A cause has a lower number
  than its effect: a `send` comes before the `receive` of the same message.
- `INCARNATION` starts at 1 and grows by one with each `restart`.
- `IMAGE` is the code that did it, as in `atto deploy`; 1 is the program. A receive
  that was waiting during an upgrade ends on its old code, so an older image can
  follow a newer one.
- `PEER` is the spawned actor or the receiver. `MAIL` is the number of the
  message in the receiver's mailbox. For `suspend` and `resume` it is the message of
  the receive that waits. An actor can have several, and a hook has none. `-` means none.
- `SHA256` is the digest of the file with the code of an image: the program, as it
  was when it started, or an image that was loaded later. Images that were
  unloaded are listed too. `build-receipt.json`, next to the program, has the same
  digest as `binary_sha256`, with what the program was built from.
- `SITE` is the statement that spawned, sent, failed, caught or waits, as a row of the compiler's list.
  `-` means that the guest did not say. `SITES` is the digest that names the list
  of an image, or `-`.
- `REASON` is for `panic_notice` and `catch`: `throw`, `raise`, `panic`, `overflow`,
  `division_by_zero`, `shift_count`, `out_of_bounds`, or `other` for every other
  failure, such as calls that are nested too deeply. `-` means that the guest did
  not say. Then the `SITE` of a `panic_notice` and the `ORIGIN` of a `catch` are `-`
  too.
- `ORIGIN` is for `catch`: the statement where the failure began, as `SITE`.
- A file without the `end` line is not complete.
- Version 4 had no `suspend` and `resume`. Version 3 had no `catch` and no `ORIGIN`. Version 2 had no `REASON`, and no
  `SITE` for a `panic_notice`. Version 1 had no `image` lines and no `SITE`.

## Limits

Each actor has a buffer for its last 256 events, and so has actor 0. A full
buffer forgets its oldest event. `DROPPED` counts these, and the numbers in
`SEQUENCE` then have gaps. If no actor dropped any, the sequence has no gaps.

Recording allocates nothing and cannot fail. The buffers take
about 12 KiB for each actor. They stay until the program ends, so this is for
debugging and not for a server that spawns actors without end.

## Source positions

A guest that was compiled for debugging says where it spawns and sends. Right
before each `ores_source_mail_spawn`, `_start`, `_send` and `_broadcast` it calls

```c
void atto_source_mail_site_v1(const uint8_t *sites, uint64_t row);
```

`sites` points to the 32-byte digest of the list and `row` is the statement. The
runtime keeps both only until that next call returns, so a call that says nothing
never gets the statement of another one. `build-native-source-cli.sh` refuses such
a guest without `ATTO_ACTOR_EVENTS=1`.

Right before a statement fails, the guest calls

```c
void atto_source_mail_fault_v1(const uint8_t *sites, uint64_t row, uint64_t reason);
```

The first call of a turn or a hook counts, so the event names the statement where
the failure began, also in a function that the actor called. Callers on the way
out may call it again. The numbers of the reasons are in
`NativeSourceMailActorsV1.h`. A turn that comes through forgets what was said.

Where the guest goes on from a failure, it calls

```c
void atto_source_mail_caught_v1(const uint8_t *sites, uint64_t row);
```

`row` is the statement with the `catch` or the `trap!`. This records the `catch`
event, and the turn forgets the failure, so a later one is named on its own. A
guest without this call must not name failures that it can catch.

Right before the guest returns to the runtime to wait, it calls

```c
void atto_source_mail_wait_v1(const uint8_t *sites, uint64_t row);
```

The `suspend` and its `resume` both have this statement. Without the call both are
recorded with `-`.

A failure in `main` is an event of actor 0, which comes before the `cancel` of the
actors that it ends. A program that was stopped by a signal has no such event.

atto-source.cranelift and `atto-llvm` make the first two calls. They refuse `catch`
and `trap!` in such a guest until they make the third one. Waits have no statement
until they make the fourth one.

atto-source.cranelift compiles such guests with `emit-debug-nominal-object-v1`,
which also writes the list, and `atto-llvm` with `--emit-debug-nominal-object-v1`:

```sh
atto-llvm --emit-debug-nominal-object-v1 source.atto UNIT new-map.json -o guest.o
ATTO_ACTOR_EVENTS=1 scripts/build-native-source-cli.sh guest.o out
out/native-cli --actor-events events.tsv --
```

`UNIT` is the name of the source in the map and in AttoIndex. The command writes
the object itself, with `clang -O2`, because the map and `build-receipt.json` name
the object and not its IR. It takes one source without imports, and refuses what
nominal coverage refuses: tasks, channels, `try`, generic declarations and `match`
inside an expression. `atto-debugger actor-capture` joins the recording, the
receipt, the map and an AttoIndex.

`tests/actor_events_v1.mjs` and `nominal-compiler/tests/nominal_actor_sites.rs`
check all of this on compiled guests.
