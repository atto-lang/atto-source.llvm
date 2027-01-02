# Event-sourced durable actors on LLVM

An event-sourced actor keeps every change as an event in SQLite, and comes back with the
same state after a crash. It can also send messages that are stored together with the
event, so that neither is lost without the other.

The files follow atto-spec, `architecture/event-sourced-storage-v2.md`. They are journals
of atto-eventlog.rs, and that program can read and continue them. atto-source.java and
atto-source.cranelift write the same files, so an actor can move between the three compilers.
A saved state is used only by the compiler that wrote it, so the first start after such a
move reads all events.

## From Atto code

A program imports the actor and sends it commands:

```atto
import class BankAccount from "./bank_account.atto";
import enum AccountCommand from "./bank_account.atto";
import transaction from std.distributed.transaction;

pub susp fnc main(): int {
  const alice = BankAccount.ref_for("alice");
  const bob = BankAccount.ref_for("bob");
  const paid = await transaction.submit("salary-1", alice.command(AccountCommand.Deposit({ amount: 100 })));
  const moved = await transaction.commit("transfer-17", [
    alice.command(AccountCommand.Withdraw({ amount: 5 })),
    bob.command(AccountCommand.Deposit({ amount: 5 })),
  ]);
  return match moved over on Committed -> 0, on Refused { refusals } -> 1, on Conflict -> 2,
    on Fault { reason } -> 3, on Unavailable { reason } -> 4, on OutcomeUnknown -> 5 end;
}
```

```sh
atto-llvm --emit-nominal-llvm-v1 main.atto -o main.ll
clang -c -O1 main.ll -o main.o
scripts/build-native-source-cli.sh main.o out
out/native-cli --journal bank.db
```

- The compiler puts the actors into the same program. `--journal` names the file that keeps
  them, and the program does not start without it.
- `submit` is for one command. `commit` does all of them, or none. Both wait until the answer
  is stored, and other tasks go on in the meantime.
- Commands that come while the disk is busy are stored together, with one disk write for all of
  them. Each of them still succeeds or fails alone. Only commands for the same actor wait for each
  other. So use many tasks if you have many transfers.
- After a crash, send the same command with the same operation ID again. It is not done twice.
- Several running programs can use one journal. Each of them opens an actor when it needs it,
  and waits up to 12 seconds if another one has it.
- The actor and its command type must be `pub` to be used from another package.
- The journal can also be on [several computers](#a-journal-on-several-computers).
- `tests/fixtures/event-sourced-program-v1` has two complete programs.

### Reading accounts

`transaction.read` gives the states of several actors of one type at one moment:

```atto
const now = await transaction.read([alice.state(), bob.state()]);
do match now over
  on Read { states } -> { stdio.println(to_string(states.get(0).balance + states.get(1).balance)); }
  on Fault { reason } -> { stdio.println("fault " + reason); }
  on Unavailable { reason } -> { stdio.println("unavailable " + reason); }
end
```

- A transfer is in both accounts or in none, also if they are in different journals. A transfer
  that a dead program left open is finished or cancelled first.
- The actor's file must say `define pub record Account`, or `pub enum`. Without that, the actor
  has no method `state`. The program sees a record as a class whose fields it cannot change.
- An actor that nobody has used yet has its first state.
- One question is for 1 to 64 actors. The same actor can be in it twice.
- The program becomes the owner of the actors, as with a command. If programs take the same
  actors from each other all the time, all of them get slower.

### A journal on several computers

The same program can keep its actors on the five nodes of
[atto-eventlog.rs](https://github.com/atto-open-infra/atto-eventlog.rs). It then goes on when
two of them fail. Build it with the client library, and name a folder:

```sh
cargo build --release --manifest-path atto-eventlog.rs/capi/Cargo.toml
ATTO_EVENTLOG=atto-eventlog.rs/capi scripts/build-native-source-cli.sh main.o out
out/native-cli --journal /etc/bank/journal   # has journal.conf and the certificates
```

- The source stays the same. A program from this build also still takes a file.
- After a crash of the program, the next one may have to wait for its actors until their lease
  ends. That is 5 seconds by default.
- The first transaction of a new group needs all of its nodes. A program does one that changes
  nothing when it starts. So start it once while all nodes are up, and after that a majority
  is enough. Otherwise, `commit` can answer `Unavailable` with `JOURNAL_OUTDATED`.
- Without a majority of the nodes, the answer is `Unavailable`, or `OutcomeUnknown` if the
  command may be stored. Send it again with the same operation ID.
- All commands of one transaction, with their events, must fit in 4,096 bytes. Otherwise the
  answer is `Fault`, and nothing is stored.
- The commands are stored one after the other here, and not together as in a file.

### Actors in several journals

Give `--journal` more than once, and the actors are spread over the files or groups:

```sh
out/native-cli --journal bank-1.db --journal bank-2.db --journal bank-3.db
```

- `transaction.commit` stays the same, also if the actors are in different journals. All of
  them change, or none does.
- **Always give the same journals in the same order.** The name of an actor decides where it
  lives. Each journal stores its own number, so a program does not start with another order.
  You cannot add a journal later yet, and a journal that already has actors cannot become one
  of several.
- **Older programs must not open one of several journals.** They would start an account again
  that lives in another one. They refuse such a file, because its `user_version` is 16. A group
  of computers cannot tell, so first update every program that uses it.
- One of the actors decides for all. If the program stops in the middle, the others wait. The
  next command for one of them finishes the transaction. Without one, any running program does
  it after 5 to 10 seconds.
- For a moment, one actor has changed and another one has not.

### Programs from several compilers

Programs from different compilers can use the same journals, also at the same time. One of
them ends the transfers that another one left open when it died.
`tests/event_sourced_mixed_programs.mjs` tests this with any number of compilers: it kills
their programs at random moments and compares every answer.

## From C++

```sh
atto-llvm --event-sourced-actor-v1 bank_account.atto -o bank_account.ll
clang++ -std=c++17 -Isrc/main/cpp/oreslang/runtime host.cpp bank_account.ll -lsqlite3
```

The compiled file exports `atto_event_sourced_program_v1`. The host opens a store and
owns the actor:

```cpp
#include "EventSourcedActorV1.hpp"
using namespace atto::event_sourced_v1;
extern "C" const Program atto_event_sourced_program_v1;

Store store("bank.db", "tenant-a");
Actor actor(store, atto_event_sourced_program_v1, "account-42"); // Recovers the state.
Reply reply = actor.submit("operation-1", command_bytes);
```

- Opening an actor makes you its only owner. The owner before you gets `Stale`.
- To retry, send the same operation ID with the same command. The reply then has
  `duplicate` set, and nothing is stored twice. It has no state.
- `Refused` is stored and final. Use a new operation ID to ask again.
- `Fault` means that the command is invalid, or that the program failed on it, for example
  with an overflow. Nothing is stored, and the ID can be used again.
- After `OutcomeUnknown` the actor is stopped. Open it again and retry.
- Every 100 events the state is saved too, so a start reads few events.

The file must start with a namespace, such as `use namespace demo.bank;`. The namespace,
the actor's name and its field name are part of the stored ID. If you change one of them,
the actor no longer finds its data.

## Sending messages

```text
define durable actor BankAccount implements EventSourced<Account, Command, Event>, Publishes<Account, Event, Receipt> as
  ...
  pure effects(Account after, Event event): Array<Receipt> { ... }
end
```

`effects` runs once for each new event, and never on replay. Its results are stored with
the event. After that the host sends them:

```cpp
for (const Effect& effect : actor.take_effects()) {
    receiver.submit(effect.id, command_for(effect));  // The ID makes a repeat harmless.
    actor.confirm(effect);                            // Once the receiver has stored it.
}
```

An effect that is not confirmed goes to the next owner again. So a receiver can see it
twice, but always with the same ID. `tests/fixtures/event-sourced-actor-v1/publishing_account.atto`
is a complete actor.

`tests/event_sourced_actor_v1_host.cpp` is a complete host.

## Several actors in one commit

A transfer changes two accounts. `Transaction` stores both changes, or none:

```cpp
#include "EventSourcedTransactionV1.hpp"

TransactionReply reply = Transaction::commit("transfer-17", {{&ada, withdraw_bytes}, {&bob, deposit_bytes}});
```

- Each actor decides its own command. If one says no, no actor changes. The reply is
  `Refused`, `part` is the first actor that said no, and `detail` is its reason. `replies` has
  the reason of each actor.
- This is one write to the disk. No reader of the file ever sees only half of it.
- To retry, use the same operation ID with the same actors and commands, in any order. A
  refusal is stored too, so it stays the answer. Other commands or actors under this ID are a
  `Conflict`.
- After a `Fault` of one actor, nothing is stored and the ID can be used again.
- After `OutcomeUnknown`, all of the actors are stopped.
- The actors can have different types. They must be different actors, at most 64, in the same
  `Store`. The limits of one command hold for all of them together.

`begin` and `finish` of `Transaction` are the same work without waiting, for hosts that
choose the thread that waits. `tests/event_sourced_transaction_v1_host.cpp` is a complete host.

## From other languages

`EventSourcedHostV1.h` is the same host in C, for languages that cannot call C++. Each
operation is split into a part that computes and a part that waits for the disk, so the
host chooses the thread that waits. atto-source.net uses it. Build it with the program, or as
a library:

```sh
clang++ -std=c++17 -O2 -shared -fPIC -fvisibility=hidden -o libatto_event_sourced.so \
  src/main/cpp/oreslang/runtime/EventSourcedHostV1.cpp -lsqlite3
```

`tests/event_sourced_c_host.cpp` is a complete host.

Several actors change in one commit with `atto_event_sourced_transaction_commit_v1`, which is
split in the same way. Use none of the actors until the reply is there. An actor that is used
before stops all of them, because nobody knows then what is stored.
`tests/event_sourced_transaction_v1_c_host.hpp` shows it.

A compiler whose Atto programs call `transaction.commit` and `transaction.read` uses `atto_event_sourced_calls_run_v1`.
It takes the requests of the library as text, opens the actors, and answers in text. All of it
blocks, so call it from the thread that waits for the disk. If `atto_event_sourced_calls_answer_v1`
returns 1, another program has an actor. Send the same request again after a short, random pause.
`tests/event_sourced_calls_v1_c_calls.hpp` shows it.

## On the actor runtime

`Actor` blocks its caller while it writes. `Service` in `EventSourcedServiceV1.hpp` runs
many actors on the runtime's pools instead:

```cpp
ActorId ada;
service.open(atto_event_sourced_program_v1, "account-42", on_open, ada);
service.submit(ada, "operation-1", command_bytes, on_reply);
```

- The actor decides on its own pool, and gives the thread back while storage writes. Other
  actors run during that time. The reply comes when the data is on disk.
- Storage work runs in another pool, on one actor for each store. The service starts no
  threads.
- An actor takes one command at a time. `submit` returns `Full` when its queue is full.
- `on_effect`, given to the constructor, gets each effect once. Keep it until `confirm` works.
- `close` frees the lane for another actor, so open as many lanes as you need at once. It
  also lets the next owner start.
- If the runtime stops an actor during a write, the caller gets `OutcomeUnknown`. The
  runtime reports the actor as done only after the write has ended.

`tests/event_sourced_service_v1_host.cpp` shows how to set up the pools.

## On several computers

`Storage` in `EventSourcedStorageV2.hpp` is the interface between actors and their journal.
`Store` is a file on this computer. `EventlogStorage` in `capi/` of
[atto-eventlog.rs](https://github.com/atto-open-infra/atto-eventlog.rs) keeps the same journal
on five computers, and a command is stored once three of them have it. The actor and its
compiled code stay the same. What changes for the host:

- **Call `renew()` of the service several times in each lease**, for example every second. An
  owner that is silent for one lease loses its actors to the next one that asks.
- `open` waits while another computer has the actor. `Actor` throws `HELD` instead.
- Each command waits for the network, about 20 ms. Give `Service` several stores, so that
  several actors can write at the same time.
- A command can be too large for this journal. It is then a `Fault`, and the actor goes on.

The C interface opens this journal with `atto_event_sourced_store_open_nodes_v1`, and several
groups with `atto_event_sourced_store_open_several_nodes_v1`. Build it
with the header and the library of atto-eventlog.rs, or the call says `NOT_BUILT_IN`:

```sh
clang++ -std=c++17 -c src/main/cpp/oreslang/runtime/EventSourcedHostV1.cpp \
  '-DATTO_EVENT_SOURCED_NODES="atto_eventlog_storage.hpp"' -I path/to/atto-eventlog.rs/capi/include
```

An actor that the next owner has taken can write nothing more, also if its computer was
only frozen and wakes up. Its next command gets `Stale`.

## How it is built

- `frontend/src/event_sourced.rs` reads and checks the source. It does not depend on LLVM.
- `src/event_sourced_native.rs` writes the LLVM code. The code allocates nothing.
- `EventSourcedStorageV2.hpp` has the encoding and the journal in SQLite.
- `EventSourcedActorV1.hpp` has recovery and the commit of one command.
- `EventSourcedTransactionV1.hpp` has the commit of one command for each of several actors.
- `frontend/nominal_shared/src/event_sourced_calls.rs` writes the class with `ref_for`,
  `command` and `state` that an importing program sees.
- `EventSourcedCallsV1.hpp` reads the commands of such a program and opens the actors. It runs on
  the thread that also reads and writes files for `std.fs`.

## Limits

- `transaction.read` is for actors of one type. C++ and C hosts have no such call for actors
  that they open themselves.
- A command from Atto code is an enum, `int`, `bool` or `string`, not a record. An actor that
  sends messages needs a C++ host.
- Each command, or each transaction, from a C++ host is its own disk write.
- Transactions work with `Actor`, with the C interface, and with one `Store` or
  `EventlogStorage`. `Service` does not have them yet.
- Actors in different files change together in Atto programs, in C++ with `Journals`, and through
  the C interface with `atto_event_sourced_store_open_several_v1`. For several groups of
  computers, C has `atto_event_sourced_store_open_several_nodes_v1`.
- While one group of several does not answer, a transaction or an opening that needs it can take
  half a minute. The host does not renew the leases of the other groups in that time, so another
  program can take their actors.
- The host sends the effects. Atto code cannot name their receiver yet.
- Files of version 1 are refused, and there is no program that converts them.
- The namespace must be written in the file. It is not taken from the folder, because
  moving the file would then lose the data.
- Tenant, actor and operation names are ASCII.
- Hex integers and strings with line breaks are refused. Java accepts them.
