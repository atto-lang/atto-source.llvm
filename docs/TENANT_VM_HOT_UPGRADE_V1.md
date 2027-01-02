# Hot upgrade of a tenant's actors

`TenantVmHost::upgrade`, or `atto_vm_c_upgrade` in the C API, gives the actors of a running tenant another version of their
code, inside the same process and the same tenant VM. They keep their references, their queued mail and the state of their
last committed turn.

## What happens

1. The host loads the new version as it loaded the first one, with the same digest check.
2. The tenant is held: no new turn of it starts. Messages are still accepted and wait. Other tenants are not affected.
3. The caller waits for the turns in progress, up to the time it gave. If that is not enough, the status is `Busy`.
4. [Receives that wait](#receives-that-wait) for an answer end first, and if the messages changed, [old mail](#old-mail) is
   handled. Both use the time that is left.
5. The new code must fit (see below). If it keeps other fields, each state is [rewritten](#a-state-that-changes) on a copy.
   All new memory is reserved. Until here nothing has changed.
6. All actors switch together, so no actor runs old code once another one runs new code.
7. An actor's memory is cleared just before its next turn, and its state is loaded from its stored bytes. Its starting hook
   does not run again. It does after a later restart.

Going back to an earlier version is another upgrade.

An operator can do this for all tenants of a program, step by step, with [`atto deploy`](ATTO_DEPLOY_CONTROL_V1.md#tenants).

The host libraries of the other backends offer it too: `TenantVm::upgrade` in atto-source.cranelift, `TenantVM.Upgrade` in
atto-source.net and `TenantVm.upgrade` in atto-source.java and atto-source.graal. They need version 8 of the C API.

## Old mail

The messages of an actor that keeps its state may change. This follows chapter 27 of atto-spec, rules 10, 12 and 19.

- An actor with waiting messages that the new version does not take handles its mail on the old code, in order, up to the
  last of those. What is behind it goes to the new code. Other actors of the tenant do not run in that time.
- It counts towards the time that the caller gave. If that is not enough, the status is `Busy`: the old code stays and keeps
  all of its mail. There is no policy that drops messages.
- Meanwhile a message has to suit both versions, whether the host or an actor of the tenant sends it:

| The message is taken by | A call of the host gets | `send` in the tenant returns |
| --- | --- | --- |
| both | its answer, from the new code | `Ok` |
| not the new version | `InterfaceChanged` | `Err` |
| only the new version, or with another reply there | `MailboxFull`: try again after the upgrade | `Err` |

After such an upgrade the host refuses messages that the new version does not take with `InterfaceChanged`. They do not reach
the actor.

The host compares only the first bytes of a message with those in the contract: the digests of its type and of its shape. It
never decodes a tenant's data.

## Receives that wait

A receive can wait for an answer from a service of the host, for example when it reads a file. It ends on the code that it
began on (chapter 27 of atto-spec, rule 13), so the tenant switches only when none waits any more.

- Answers to an actor whose receives wait are still delivered. They are handled on the old code, before the actor's other mail.
  No other receive starts, except for old mail.
- Whether the new version takes such an answer does not matter. It is for the old code.
- It counts towards the time that the caller gave. If that is not enough, the status is `Busy`. The receives go on waiting on
  the old code, and nothing is lost.
- How many receives wait is the tenant's word. One that never says 0 cannot be upgraded, and no other tenant notices.
- Actors that [stay on their old code](#actors-without-state-to-take-over) are not waited for.

## A state that changes

A new version may keep other fields. This follows chapter 27 of atto-spec. The host looks for a way in this order:

1. An `upgrade from` block of the new version that names all fields of the old one, in any order.
2. A `downgrade to` block of the old version that names all fields of the new one. This is how a tenant goes back.
3. No block: every old field is in the new version with the same name and type, and every other new field has a literal.

Each state is rewritten in one turn of its own, in an instance and a part of the cage that hold nothing else. So the time limit,
the stack limit and the checks of any other turn apply. It gets a copy, and it cannot send, spawn or stop. Starting hooks do
not run. Several actors can be rewritten at the same time, up to `max_parallel_turns`.

- If one of them fails, `upgrade` returns `GuestError` and the number of the kind. All actors go on with the old code and the
  old state, and no restart is counted. A library built with `--guard` cannot be contained like that: as with any other
  fault in it, the tenant ends.
- It counts towards the time that the caller gave. When that is over, the turns are interrupted and the status is `Busy`.
- An actor that has stored nothing yet is not rewritten.
- It needs memory while it runs: a second copy of every state that changes, and room for at least one more actor. If the
  tenant's limit does not hold that, the status is `HeapBudget`.

General actors can do this, unless their state has an array. `check_upgrade` only says whether there is a way.

## What has to fit

A library says it in a second symbol, `atto_vm_guest_contract`: for each kind a digest of its name and its
`init` arguments, one of the form of its state, where the host tells it that it was taken over, its messages, and its fields and
blocks, and where it stores how many receives wait. That is version 4 of the contract. A library with an older one runs, and has to be built again before it can be
upgraded.

| Status | Reason |
| --- | --- |
| `NoContract` | One of the versions has no contract, or one that contradicts its module |
| `InterfaceChanged` | A kind has another name or other `init` arguments, has another number, has less room for a message, or is gone while an actor needs it. Or its messages changed, and it keeps no state or a service of the host plays it |
| `StateChanged` | A kind with a live actor keeps its state in another form, and there is no way from one to the other |
| `GuestError` | The tenant's code failed while it rewrote a state |
| `HeapBudget` | The tenant's limit does not hold the new memory. Actors whose size changes need the old and the new at once, and so do states that are rewritten |
| `Busy` | A turn, a receive that waits, the old mail or the rewriting did not end in time, or another upgrade is under way |

New kinds may be added after the old ones. So the last kinds may also be gone in the new version, for example when a tenant goes
back. That works once no actor needs them. These do: an actor or a service of such a kind, also one that is stopping and still
has work, and an actor without state to take over whose code could start one. Until then the status is `InterfaceChanged` and
nothing changes. The host never ends an actor to make a version fit.

`atto-lower-guest` writes the contract of a module with typed actors. The module's section `atto.tenant.actors.v1` has the
messages already. Right after each `actor` line there has to be `state`, a tab, and `atto.state.v1.` with 64 hex digits that
name the type of its state. If one actor has no such line, the library gets no contract. `--state-bytes` has to stay the same.
After it come the `field`, `upgrade`, `downgrade` and `other` lines, which `nominal/wasm/src/tenant.rs` of atto-source.rs
describes. An actor with such lines must export `atto_migrate_n`.

## Actors without state to take over

`main` is one. Such an actor stays on its old code until it ends, and `left` counts them. The old library then stays loaded
until the tenant ends. Otherwise it is unloaded when `upgrade` returns.

## Not there yet

- Actors that take one `int`, compiled by `oreslang-llvmc`, have no contract.
- Actors that answer requests cannot change what they keep. The others can, and take their arrays of numbers and strings along.
- An enum is one message type here. If one of its cases changes, all waiting messages of that enum are old mail. Chapter 27
  would give the cases that did not change to the new code. No message is lost, and the order stays.
- A tenant's `send` does not say why it was refused. Its `SendError` is the same for a full mailbox and a closed one.
- This does not change which tenants may run untrusted code. The same admission applies to every version.
