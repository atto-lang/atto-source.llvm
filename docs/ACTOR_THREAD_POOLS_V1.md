# Thread pools of a compiled program

Tasks and actors share operating system threads, called carriers. Which carriers
depends on the kind of actor (atto-spec chapter 06 and runtime control loop v1,
section 5). All pools are in the one process of the program.

| What runs | Where |
| --- | --- |
| `main`, shared actors, and the tasks of both | the shared pool: `--carriers N`, 4 by default |
| an `isolated` general actor | a pool of its own with one carrier, which runs its turns and its tasks and nothing else |
| a native thread (`thread.create`) | a thread of its own: `--threads N`, 0 by default |
| an `untrusted` actor | only inside a tenant VM, whose host has carriers of its own. Both compilers refuse it in an ordinary program |

- One carrier is enough for an isolated actor, because the turns of an actor
  never overlap. It starts when the actor is spawned and ends with the actor. Its
  name is `own:` and the name of the actor.
- `--isolated-actors N` limits how many may live at once: 64 by default, 0 to
  1024. A spawn past the limit fails with `E_SPAWN_QUOTA`, which `trap!` can
  take. It never falls back to the shared pool.
- A message or a wake for an actor in another pool is queued there. The sender's
  carrier never runs the receiver's code. The `workers` supervisor hears of the
  end of an isolated child in the shared pool.
- A live upgrade cannot change whether an actor is isolated.
- With a schedule plan (`atto test --race`) everything runs on one carrier, also
  isolated actors, so that an order can be repeated.

## Tasks inside an actor

A receive, a receiver, `on_start` and the other hooks can start tasks. Such a task
belongs to its actor: it runs on the carrier of the actor, never at the same time
as another turn of that actor, and its memory counts as memory of the actor.
While a task waits, other messages of an ordinary actor can be handled. A `serial`
actor still finishes one message, with its tasks, before the next one.

- A turn that ends first cancels its unfinished tasks. They run their cleanup, and
  only then is the turn over. The same holds for a function that starts tasks.
- A task that failed without anybody awaiting it fails the turn, so the supervisor
  hears of it. An awaited failure can be taken with `trap!`.
- A panic in a task stops the actor and skips `defer` and `finally`, as a panic in
  the receive does.
- An actor may have 128 tasks at once. Starting another one fails.
- A task cannot use the state of the actor, and actors cannot create channels yet.
Work on a carrier is cooperative: it goes on until it waits. Every sleep ends the
turn, also `process.sleep_async(0)`, so a loop can use that to let others run.

A pool keeps one kind of work from holding up another. It is not a security
boundary: see `NativeOresVM.h` and the tenant VM documents for that.

When `main` returns, its unfinished tasks are cancelled and end, with their
cleanup, and then its actors finish. This does not change the result of `main`.
A task that failed without anybody awaiting it makes the program end with status
1 and a message.

## `task scope { }`

A scope waits for the tasks that its body starts. It works in `main`, in tasks and
in actors.

- A body that ends normally, or with `return`, `break` or `continue`, waits for its
  tasks. A body that fails cancels them first, and its own failure stays.
- A task that fails cancels the other tasks and stops the body: in the wait it is
  in, if that has no result yet, or else at its next one. Starting a task in a
  failed scope stops the body too. Output that is being written is not cut short.
- The stopped body runs its `defer` and `finally` blocks, newest first. A `catch` or
  `trap!` inside does not see the stop. The scope then throws what the task had
  thrown. A panic of a task stays a panic.
- A cleanup that was already running ends before the body stops. A cleanup may open
  scopes of its own.
- With nested scopes, a failure stops the body of the scope it belongs to, with
  every scope open inside. Their tasks end before the cleanup outside them runs.
- Cancelling a task is not a failure.

A function without a scope block that starts tasks cancels what is left when it
returns, as described above. `task scope supervise` and deadlines are not supported.
The rules are in atto-spec, decision 2027-01-01 "a failing child also stops the
scope body". The code is in `AttoSourceTaskScopesV1.inc`.

Tests: `scripts/test-native-programs.sh` in atto-source.cranelift, with the
suites `actor-pools-v1`, `tasks-v1`, `actor-tasks-v1` and `task-scope-v1`.
