# Native actor guest-panic containment v1

A checked failure in guest arithmetic (overflow, division by zero, bad shift)
used to execute `llvm.trap` and kill the OS process, including every other
actor in it. In a native actor handler it now fails one actor.

## What happens on a panic

1. The compiled handler drops its live actor-owned temporaries, newest first.
2. It calls `oreslang_source_actor_panic()` and returns.
3. The runtime cancels the turn's logical frame, records failure code
   `ORES_SOURCE_ACTOR_FAILURE_PANIC` (`0xA7700003`), seals the actor and sends
   its supervisor one PANIC notice.

The actor accepts no more messages. Field writes made earlier in the failed
turn are not rolled back, but nothing can read them through the sealed actor.

## Panics in called functions

A function reachable from a handler gets a private `<name>.actor.contained`
clone that returns `{value, panicked}`. Each call checks the flag and returns
early. `return f(x)` forwards the pair unchanged, so tail calls stay tail calls.
The original function is unchanged and still traps when called outside a handler.

There is no `longjmp` and no skipped frame, so only functions with nothing to
release are cloned: their calls may only be intrinsics or other such functions.

## Still stops the process

- A panic in a callee that owns heap storage, uses arrays or records, or calls
  the runtime or a function pointer. It is not cloned.
- A panic in a field initializer.
- Native stack overflow from unbounded recursion.
- Any panic outside an actor turn, for example in `main`.

Task bodies already report `ORES_SOURCE_ACTOR_FAILURE_TASK` and are unchanged,
as are wasm32 and tenant-VM guests.

## Test

    ATTOLANG_LLVMC=build/oreslang-llvmc CLANG=clang \
      scripts/test-atto-actor-guest-panic-v1.sh

It links compiled `.atto` actors with the runtime under ASan/UBSan at `-O0` and
`-O2`. A control run puts the trap back and must die by signal.

## Cost

Callee clones add one predictable branch per call. A recursive `fib(35)` at
`-O2` on an Apple Silicon Mac ran 1.02-1.06 times as long as the trapping
version (best of 15). That is close to the worst case, because the function does
almost nothing else.
