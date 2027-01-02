# The stack limit of compiled code

A program that calls too deeply fails. It does not end in a signal, so an actor or
a thread that does it fails alone. Two things bound a call in code from
`atto-llvm` and from atto-source.cranelift:

- **The number of calls.** A chain has at most 512 calls.
- **The stack that is left.** The caller compares its stack pointer with the
  lowest address that compiled code may reach on this thread.

The function that is refused is not entered, and its caller fails as in a panic.

## How it works

Every compiled function takes one word, its call depth:

| Bits | Content |
| --- | --- |
| 0-14 | The number of calls |
| 15 | The code runs for an actor, so a panic skips cleanup |
| 16-63 | The lowest stack address that compiled code may reach, or 0 when it is not known |

Code that the runtime calls (`main`, a receive, a task, a thread) asks
`atto_native_stack_limit_v1` in `NativeRecordRegion.c` and passes the answer on.
A frame that waits can go on with another thread, so it asks again each time it
goes on. The runtime finds the limit once for each thread.

The limit is above the end of the stack by 64 KiB, by 128 KiB with the address or
the thread sanitizer, and at most by a quarter of the stack. That room is for the
frame of the last call and for the runtime and system functions it uses. A
function whose frame may need more than 16 KiB also checks its own frame when it
starts.

## What it does not do

- It does not bound the stack that the runtime or a system function uses. That has
  to fit in the room above.
- It does nothing on a stack that the system does not know, and on systems other
  than macOS and Linux. The number of calls is still bounded there.
- An object file from a compiler with this check needs a runtime with
  `atto_native_stack_limit_v1`. Older objects work with the newer runtime.

The programs `deep-stack` and `deep-main` in `tests/fixtures/threads-v1` overrun a
small stack in an actor, a thread and `main`.
