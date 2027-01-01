# Saved actors, version 1

A saved actor belongs to a key, such as a customer number. Its state and its
waiting messages are in an SQLite file, so the actor continues after its process
has ended. A C or C++ program hosts the actors of a compiled guest.

Interface and rules: `src/main/cpp/oreslang/runtime/AttoSavedActorsV1.h`.
Example of a host: `tests/saved_actor_host_v1_test.cpp`.

## Build a host

```sh
atto-llvm --emit-nominal-llvm-v1 ledger.atto -o ledger.ll
clang -Wno-override-module -O2 -fPIC -c ledger.ll -o ledger.o
clang++ -std=c++17 -I src/main/cpp -c host.cpp -o host.o
ATTO_SAVED_ACTOR_HOST=host.o scripts/build-native-source-cli.sh ledger.o out   # out/native-cli
```

Another version of the guest is an actor image, made by
`scripts/build-actor-image.sh`.

## What one message does

1. `atto_saved_tell` stores the message. For a new key, it first runs `on_start`
   and stores the first state together with the message.
2. `atto_saved_start` loads the key into the actor of its shard and starts the
   receive. The caller does not wait for it.
3. `atto_saved_finish` saves the new state and consumes the message in one
   transaction, once the receive and its tasks have ended.

If the receive fails, nothing is saved and the key stops, with the message still
waiting. Other keys go on. The host then resumes the key, with or without that
message.

State that the actor changes before an `await` is saved only when the whole
receive has ended. Ordinary actors commit at every `await`.

A receive cannot start actors or threads, and cannot send to other actors. They
would do their work although the turn is never saved.

## Outputs

`self.send(value)` in a receive gives the host an `int`, `bool` or `String`. The
outputs of a message are saved together with the state, and then go to the `sink`
of the table in order. A receive that fails has no outputs. At most 4096 belong to
one message.

The ID of an output is the message ID, `/` and its position, such as `order-7/0`.
After a crash the same output can come again, with the same ID. If the sink does
not take an output, the message counts as done but the key stops. The host offers
the outputs that are left when it resumes the key.

`define durable actor` says that the actor must be stored. A program cannot `spawn`
such an actor, or one that uses `self.send`: nothing would keep its state or take
its outputs. An actor without the word can still be a saved actor.

## Versions

`atto_saved_move` gives one shard another version. The state of a key is converted
when its next message runs, and both are saved together. So a key that was not in
memory during the change is converted later, and is never read with the wrong
fields. `atto_saved_convert` converts the keys that get no messages.

While shards run different versions, each version needs a way back to the others:
a `downgrade to` block, or no block if the fields allow it. To start a version
without one, close the table and open it on that version.

An array is carried over if it keeps its name and type. A migration block cannot
be used for an actor with arrays.

## Limits

- Keys have ASCII characters only. Java and .NET accept other characters in
  Unicode normal form C, which this runtime cannot check.
- The state of a key is at most 1 MiB. All tables of a host have at most 1023
  actors: one for each shard, and one more for each table.
- `atto deploy` does not reach saved actors yet.
