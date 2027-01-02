# Chosen schedules for programs under test

`ATTO_SCHEDULE_CONTROL=1 scripts/build-native-source-cli.sh GUEST.o OUT` links a
compiled program with a runtime that runs its turns in an order the caller
chooses, on a virtual clock, and writes down what each turn did. It is what
`atto test --race` in atto-test.rs runs. It works for the objects of both
atto-source.llvm and atto-source.cranelift, because they share this runtime.

    native-cli --schedule-plan PLAN --schedule-trace TRACE -- [program arguments]

The plan and trace formats are in
`src/main/cpp/oreslang/runtime/AttoScheduleControlV1.h`.

A program that is run thousands of times is started once:

    native-cli --schedule-serve PATH -- [program arguments]

PATH is a file, or `shm:NAME` for POSIX shared memory, that holds an
`AttoScheduleBlock`. The caller writes the plan and the input there and sends a
newline; the process forks, the child makes that one run, and its trace and
output are in the block when the answer arrives. No run opens a file. A served
run gives the same trace as one that was started by itself.

- The same plan gives the same trace, byte for byte.
- An empty plan gives the runtime's own order on one carrier.
- Exit 97 is a deadlock: main has not finished, and nothing can run, no timer
  is armed and no descriptor is watched. Exit 98 is the turn limit.
- An ordinary build contains none of this and refuses both options.

## Elements of arrays

`ATTO_SCHEDULE_CONTROL=2` also writes down which elements of an array in actor
state each turn read and wrote, as `r`, `w` and `v` records. Without them a lost
update of an array can go unseen: if every order loses it, no two runs differ.

Compiled code loads and stores elements without a call into the runtime, so the
program has to tell. Both compilers can add a call in front of each access:

- atto-llvm: compile the `.ll` with `clang -fsanitize-coverage=func,trace-loads,trace-stores`
- orescranelift: `emit-race-nominal-object-v1`

Without these calls the records have what goes through the runtime and every
element whose value changed, but not reads in loops. Loading a length only to
check an index does not count as a read of the length.

What it does not reach:

- Orders inside one turn. Two sends of main that have no `await` between them
  always arrive next to each other.
- With `1`, reads of arrays in actor state. Compiled code reads those in place; the
  trace has their writes, and their contents when the actor ends, as digests.
- Actors of the older kinds (pipe, unary). Their turns appear as `M` records
  without details.
- Memory races between carrier threads of the runtime itself. There is one
  carrier here; the ThreadSanitizer tests cover those.

Test: `node tests/schedule_control_v1.mjs --compiler atto-llvm`.
