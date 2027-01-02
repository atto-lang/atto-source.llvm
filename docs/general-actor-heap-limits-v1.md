# Heap limits for general actors

Every general actor (`receive(ActorMail<T>)`) has one private heap. It holds the
actor's state, its suspended receives, and the objects, strings and arrays that
its receives create. Queued messages and `Bytes` values are outside it. This
applies to programs compiled by LLVM and by Cranelift.

| Launcher option | Limits | If not given |
| --- | --- | --- |
| `--actor-heap-bytes N` | the heap of each actor | 64 MiB (1 MiB on a 32-bit host) |
| `--actor-heaps-total-bytes N` | all those heaps together | no limit |
| `--actor-mailbox-bytes N` | the messages that wait for each actor | no limit |

```sh
./native-cli --actor-heap-bytes 1048576 --actor-heaps-total-bytes 268435456 --
```

- The two heap options take at least 131072 bytes, which is enough for a small actor.
  `--actor-heap-bytes` cannot be larger than the default.
- A heap counts with the memory it has committed, in steps of up to 64 KiB. That
  memory counts until the actor ends or restarts, also while it is unused.
- A receive takes room for 4,096 arrays, which is 66 KB, unless the compiler knows that
  neither its code nor anything that it calls can have one. A small actor without arrays
  counts with 64 KiB.
- An actor whose receive needs more than either limit allows fails: that turn is
  undone and the actor restarts with its last committed state. Other actors are
  not affected. If there is no room for a new actor, `spawn` fails or the actor
  fails to start.
- A restart releases the old heap before it makes the new one. In between the state
  is outside both, and it still counts. Each text and array of the state is copied
  on its own, so at most the largest one is in memory twice, uncounted, for a moment.
- During a hot upgrade with changed state an actor has two heaps, and both count.
  If the second does not fit, the actor keeps its old code and state.
- An actor has room for 512 waiting messages, and with `--actor-mailbox-bytes` also
  for that many bytes. A message counts with its texts and `Bytes`, and with 8 bytes
  for each value, object and field. It counts from the `send` until its receive starts.
  A `send` that finds no room returns a `FULL` error and changes nothing. A message
  that is larger than the whole limit gets `FULL` every time, and the error says so.
- An actor that ends after a failure loses the messages that wait for it. The program
  says how many: `actor Worker lost 3 messages that it had not received`.
- If `main` fails or the program is stopped, the messages that wait are dropped. At
  its end the program says how many, for all its actors together: `3 messages were not
  handled, because main failed`, or `because the program was stopped`.
- If the turn that sent them fails, its messages are never delivered and their room
  is free again.

## How many actors a program can have

With LLVM, 1,024 general actors can live at the same time. After that, `spawn` fails
with `E_SPAWN_QUOTA: native actor limit`. An actor that has ended makes room for a new
one, so a program can spawn any number of them one after the other.

- An `ActorRef` of an ended actor stays valid and never names a later one: `send`
  returns an error and `get_done()` completes. About 2 KB stay in memory for that, for
  each actor that has ended, until the program ends.
- An actor that a worker scope supervises keeps its place until the program ends,
  because its end is still to be reported to that scope.

## When an actor ends, so do the actors that it spawned

An actor belongs to the actor whose receive or hook spawned it, and otherwise to
`main`. When an actor ends, after `stop!` or for good after a failure, the actors
that it spawned are told to stop. They take no more messages, handle those that they
have accepted, run `tear_down` and release their heaps. Then the same happens to the
actors that they spawned.

- An actor that is to live longer has to be spawned by `main` or by an actor that
  lives as long. Sending its `ActorRef` elsewhere does not change who it belongs to.
- The end of the first actor does not wait for the others. Use `await child.get_done()`
  in `tear_down` where the order matters.
- A restart after a failure is not an end. The state is kept, and the actors that it
  refers to go on.
