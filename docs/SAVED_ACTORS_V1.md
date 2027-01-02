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

Each save waits for the drive. Saves that wait at the same moment share one SQLite
transaction, up to 64 of them, so many keys at once are much faster than one key. A save
holds its thread and its shard, so no more of them share than there are threads and shards:
to profit, call these functions from several threads. If one save is refused, the others are
still made. If the transaction itself fails, as with a full disk, all of them fail.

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

## How long a message ID is remembered

The receipt of a message keeps it from running twice. After 7 days it is removed,
so that the file does not grow for ever; `remember_ms` of a table sets another
time, and a negative one keeps receipts. A sender must not repeat a message later
than that: it would run again.

- The time counts from when the message was accepted. A receipt stays longer if
  the message has not run yet, or if one of its outputs was not delivered.
- Receipts are removed while the host starts messages, at most 256 per call and in
  a transaction of their own. There is no thread for it.
- The table `durable_inbox_times` notes once an hour how many messages the file has
  had. Receipts that are in the file when it is first opened with this version
  therefore stay for another 7 days.
The inbox of a saved actor has no limit. So `mailbox { capacity: ... }` does not
compile in an actor that only a host can run, and it has no effect for another
actor when a host runs it.

## Several processes

Several processes on one machine can run one actor type on one file, and share its
shards. They may be programs of atto-source.java and atto-source.net, too. Give the
table a name in `share_as`, and call `atto_saved_share` in the loop that starts
messages:

```c
options.share_as = "ledger-1";
atto_saved_table_open(host, &options, &table);
while (running) {
    atto_saved_share(table);
    for (uint32_t shard = 0; shard < shards; ++shard)
        atto_saved_dispatch(table, shard, NULL); /* NOT_OWNER if another process has it */
    /* ... and wait a little if there was nothing to do */
}
```

- **Who runs a shard.** Each process gets the same number of shards, or one more. When
  one joins, the others give it some of theirs, each after its running message. All
  processes need the same number of shards; `atto_saved_share` refuses another one.
- **Messages.** Any process may accept a message for any key. The process that has the
  key's shard finds it in the file at its next `atto_saved_share`.
- **A process that dies.** It counts as dead when it has not called `atto_saved_share`
  for the time of its lease, 10 seconds if `lease_ms` does not say. Then the others take
  its shards and run the messages that wait there. A process that closes its host gives
  its shards back at once. Call `atto_saved_share` between messages: a loop that runs
  many of them first may lose its own lease.
- **A process that was only slow** may still believe that it has a shard. That does no
  harm: a key is taken over only if the process has the shard, in the same transaction,
  and that raises the key's epoch, without which nothing is saved. An output can be
  delivered by both, with the same ID.
- **A key that stopped** is stopped only in the process where it did. When its shard
  moves, the next process tries it again.
- **Versions.** Each process has its own versions and its own `atto deploy`. A process
  with an older version cannot continue keys that a newer one saved, unless it was given
  the newer one. They stop there. A canary counts only the messages of its own process:
  if the shards that try the new version are in other processes, it ends without evidence
  and goes back.

SQLite lets one process write at a time. A process that stands still in the middle of a
write, for instance in a debugger, blocks all others until it goes on or ends. After 30
seconds their calls fail, and the keys that they were saving stop. While one stands
still in a read, the file's log (`-wal`) cannot be reset and grows with every message.

The tables are `durable_processes` and `durable_shards`. A table without `share_as` does
not look at them, so do not use both kinds on one file at the same time.

## Versions

`atto_saved_move` gives one shard another version. The state of a key is converted
when its next message runs, and both are saved together. So a key that was not in
memory during the change is converted later, and is never read with the wrong
fields. `atto_saved_convert` converts the keys that get no messages.

While shards run different versions, each version needs a way back to the others:
a `downgrade to` block, or no block if the fields allow it. To start a version
without one, close the table and open it on that version.

A state can have fields of `int`, `double`, `bool` and `String`, enums of these, and arrays
and columns of them. All of it may have 1 MiB, and each message saves it again.

An array is carried over if it keeps its name and type. A migration block cannot
be used for an actor with arrays.

## Changing the version with `atto deploy`

Open an endpoint ([ATTO_DEPLOY_CONTROL_V1.md](ATTO_DEPLOY_CONTROL_V1.md)) and name
it in the table's options. Then `atto deploy` stages a version, gives it traffic,
runs a canary, promotes it and takes it back, without closing the table:

```c
AttoDeployControlV1 *control;
atto_deploy_control_open_v1("/run/ledger/deploy.sock", &control);
atto_deploy_control_use_store_v1(control, "/var/lib/ledger/versions", "build-41"); /* optional */
options.deploy = control;
atto_saved_table_open(host, &options, &table);
atto_deploy_control_started_v1(control);
/* in one thread: */ atto_deploy_control_poll_v1(control, 100);
/* at the end: */ atto_deploy_control_close_v1(control); atto_saved_close(host);
```

- A member is a shard. All keys of a shard run the same version. With traffic of
  25% and 64 shards, the first 16 shards run the new one.
- `stage` refuses a version that could not go on with what the file holds, or that
  could not be taken back, and says why.
- A shard that runs a message changes when the message has ended. Before `promote`
  succeeds, every shard has changed.
- After `promote`, or a canary that passed, the keys that had stopped on the old version
  are tried again. Until then they wait, so they do not count against the new one.
- When traffic goes down, by hand or because a canary failed, nothing waits for the
  messages that still run on the new version. They are stopped, nothing of them is
  saved, and they run again on the old version. So do the messages on which the new
  version failed. What they did outside the actor may have happened already, as
  after a crash.
- After an abort or a rollback, the keys that the new version saved are converted
  back a few at a time. The version is unloaded when no key needs its `downgrade to`
  block. If some cannot be converted, it stays loaded, and this is tried again
  every 30 seconds.
- A canary counts messages that were saved, and keys that stopped or could not start.
- If the process ends while a version is being tried, the next one starts on the
  version before, as after an abort. With a store it also loads the tried version, which
  runs nothing: the keys that it saved go on through its `downgrade to` block, and it is
  unloaded once all are converted. So no key is lost to a crash between a promote and its
  record either.
- Without a store, or if that version cannot be loaded, keys that only it can read stop
  with their next message, the others run, and `atto_saved_error` says so after the table
  opens. Stage that version again and they go on; after an abort they no longer need it.
  Without an endpoint such a table does not open.
- An `on_start` that fails counts as a failure of its version. One that is running
  when its shard goes back is stopped, and the old version starts the key. Until
  then no new key of the table can start: they start one after another.
- With a store, the next process starts on the promoted version. If that fails, it
  starts on `options.version` and `atto_saved_error` says why.
- `compare` is refused: a hidden copy of an actor would need the stored state.
- `--key-argument` and `--drain-policy` are refused, as both are for actors that
  live in memory.

## Watching it

`atto_saved_metrics` gives numbers about a table as text that Prometheus and others read: keys in
memory and keys that stopped, messages and outputs that wait, what each version ran, stopped and
converted, and the time of the saves. The host serves it from its own HTTP server, as
`application/openmetrics-text; version=1.0.0; charset=utf-8`. It counts in the file, so ask every
few seconds and not for every message. `atto_saved_next_stopped` names the stopped keys with
their reasons. Those are not in the text, as they can be private.

| Watch | It means |
|---|---|
| `atto_durable_keys_stopped` above 0 | Keys wait for `atto_saved_resume` |
| `atto_durable_messages_waiting` keeps growing | Messages arrive faster than they run, or their keys stopped, or no process has the shard |
| `atto_durable_outputs_waiting` above 0 for long | The sink fails |
| `atto_durable_save_seconds` gets slower | The drive is the limit |
| `atto_durable_removal_failing` is 1 | The file keeps growing |

The names are the same on Java and .NET. The label `node` is the number of the version here. What
waits is counted for all processes that share the file, so do not add up these two numbers.

## Limits

- Keys have ASCII characters only. Java and .NET accept other characters in
  Unicode normal form C, which this runtime cannot check.
- The state of a key is at most 1 MiB. All tables of a host have at most 1023
  actors: one for each shard, and one more for each table.
