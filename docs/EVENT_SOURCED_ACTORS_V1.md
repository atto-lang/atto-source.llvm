# Event-sourced durable actors on LLVM

An event-sourced actor keeps every change as an event in SQLite, and comes back with the
same state after a crash. It can also send messages that are stored together with the
event, so that neither is lost without the other.

The files follow atto-spec, `architecture/event-sourced-storage-v2.md`. They are journals
of atto-eventlog.rs, and that program can read and continue them. atto-source.java still
writes version 1, so an actor cannot move between the two compilers until it has version 2.

## Use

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
- All disk work runs on one actor in another pool. The service starts no threads.
- An actor takes one command at a time. `submit` returns `Full` when its queue is full.
- `on_effect`, given to the constructor, gets each effect once. Keep it until `confirm` works.
- `close` frees the lane for another actor, so open as many lanes as you need at once.
- If the runtime stops an actor during a write, the caller gets `OutcomeUnknown`. The
  runtime reports the actor as done only after the write has ended.

`tests/event_sourced_service_v1_host.cpp` shows how to set up the pools.

## How it is built

- `frontend/src/event_sourced.rs` reads and checks the source. It does not depend on LLVM.
- `src/event_sourced_native.rs` writes the LLVM code. The code allocates nothing.
- `EventSourcedStorageV2.hpp` has the encoding and the journal in SQLite.
- `EventSourcedActorV1.hpp` has recovery and the commit of one command.

## Limits

- Atto code cannot start or call these actors yet. A C++ host does it.
- All actors of a service share one disk queue, and each command is its own disk write.
- One computer with one disk. Copies on other computers need the Raft version of the journal.
- The host sends the effects. Atto code cannot name their receiver yet.
- Files of version 1 are refused, and there is no program that converts them.
- The namespace must be written in the file. It is not taken from the folder, because
  moving the file would then lose the data.
- Tenant, actor and operation names are ASCII.
- Hex integers and strings with line breaks are refused. Java accepts them.
- Java refuses some `==` comparisons and `const` values that use an `int` from a field,
  such as `s.balance == c`. This compiler accepts them.
