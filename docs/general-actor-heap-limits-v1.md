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
- An actor whose receive needs more than either limit allows fails: that turn is
  undone and the actor restarts with its last committed state. Other actors are
  not affected. If there is no room for a new actor, `spawn` fails or the actor
  fails to start.
- During a hot upgrade with changed state an actor has two heaps, and both count.
  If the second does not fit, the actor keeps its old code and state.
- An actor has room for 512 waiting messages, and with `--actor-mailbox-bytes` also
  for that many bytes. A message counts with its texts and `Bytes`, and with 8 bytes
  for each value, object and field. It counts from the `send` until its receive starts.
  A `send` that finds no room returns a `FULL` error and changes nothing. A message
  that is larger than the whole limit gets `FULL` every time, and the error says so.
- If the turn that sent them fails, its messages are never delivered and their room
  is free again.
