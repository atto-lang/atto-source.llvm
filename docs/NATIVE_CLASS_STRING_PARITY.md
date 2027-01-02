# Native class imports, strings and console output

The LLVM backend compiles the two-file `Foo` example in
`tests/fixtures/native-class-string/` to machine code. It uses the same source
as Java, including `import class`, `define pub class`, fieldless instance
methods, private `self` calls, typed `val` declarations, and the omitted
semicolon before the private method's closing brace.

From the repository root, after building `oreslang-llvmc`:

```sh
./scripts/compile-aot.sh tests/fixtures/native-class-string/main.ores /tmp/ores-foo
/tmp/ores-foo
```

Set `CLANG` if Clang is not on PATH. The driver emits LLVM IR and links the C11
runtime where needed. The executable needs no Java installation, interpreter,
JIT or tracing garbage collector. Its exit status is zero and stdout is exactly
`hello world\nhiiii 2hiiii`, without a final newline.

## Implementation and lifetime

Strings are immutable UTF-8 sequences with explicit lengths, including embedded
NULs. This follows the shared `oreslang-common-source/docs/STRING_ABI_V1.md`
contract: ordinary String extent is never discovered with `strlen`.
`NativeCString` is a separate explicit FFI adapter whose payload length
excludes its trailing NUL and whose conversion rejects embedded NUL instead of
truncating the source value. Checked scalar types keep string handles distinct from guest integers.
Literal bytes remain static; concatenations own native buffers. A thread-local
root invocation region owns the descriptor table and concatenation buffers.
Its OS entry wrapper creates the region before guest execution, drains console
output after guest execution, and then deterministically frees the region.
There is no tracing, reference counting or runtime evaluation of source code.

The current limits are 65,536 descriptors and a conservative 64 MiB cumulative
string-byte budget, counting literal and concatenation lengths. A compiled
program that exceeds one prints its queued output and the reason, for instance
`atto: stopped: more than 65536 strings in memory`, and aborts with SIGABRT.
Other regions, such as an actor turn, latch the failure and the turn fails.
These are bounded implementation limits, not the final language-wide memory
policy.

Text made only to be printed uses neither. A printed int or bool is rendered
inside its output record, and the joined text of a multi-argument print is
owned by the output queue and freed once written, so at most 1,024 such
records of up to 64 KiB each are held at a time. In a root region with console
output, a literal in the source uses one descriptor however often it is
evaluated, because its bytes are static. A loop may therefore print ints, bools
and literals without a limit.

Every other string that guest code creates keeps its descriptor and bytes until
the loop round that made it ends: concatenation, `to_string`, `replace_literal`
and, without console output, a literal. A loop may therefore create any number
of them. A program cannot observe this, because strings are immutable values.
`NativeRecordRoundsV1.hpp` decides it on the finished LLVM module, together with
the records of the round (see `NATIVE_SCALAR_SUMS.md`):

- A local variable, or a field of a local object, that holds a string keeps it.
  The runtime moves that string down and gives the variable its new handle.
- Text in an `Option`, `Result` or class value that the round made goes with it.
- The loop frees no text if a round puts a string anywhere else that may outlive
  it: in an array, in an object through a loan or a method, or in an older class
  value. The same holds if it calls `split`, or a function that the compiler
  does not know.
- It also frees no text if a round puts a string in a record while a variable
  from before the loop keeps a record of that round.

The output queue copies printed text of up to 4 KiB in such a program. For
larger text the end of the round waits until the writer has written it.

Strings outside a loop stay until the enclosing loop round ends or `main`
returns, so deep recursion and arrays can still reach the limits. The current
allocator is not yet a long-running server string allocator.

Test: `tests/native_string_rounds.sh`.

Leading console effects and local declarations lower in source order using
compiler-owned anonymous slots. This preserves effects in initializers rather
than hoisting declarations above prints. Import visibility, private instance
methods, receiver borrowing and fieldless object liveness remain checked.

## Console argument parity

The native host compiler accepts multiple `string` arguments in
`stdio.print(a, b, ...)` and `stdio.println(a, b, ...)` (up to 32
arguments). It evaluates each expression exactly once, left to right,
concatenates without implicit separators, and emits one console operation.
`println` appends one newline; `print` does not.

The compiler lowers this through its **existing typed String addition and
region-owned string runtime** rather than a second parser or a direct libc
`printf` escape hatch. The closed scalar literal profile additionally folds
mixed String/int/bool literals (including signed int boundaries) into one
bounded UTF-8 record, preserving print/println newline semantics. Dynamic
mixed String/int calls still reject before IR emission; this is not a claim
of general dynamic stringification.

The native class/String parity runner includes the cross-file `Foo` program
with `stdio.println("x", x)`, side-effect-order tests, mixed literal
positive cases, and dynamic mixed-type rejections. This is a source-to-native regression; an unexecuted CI job does
not constitute verification.

## Nonblocking console transport

Guest print calls enqueue immutable views, or text the queue owns, in a bounded 1,024-record SPSC queue.
One same-process output reactor writes using `O_NONBLOCK` and readiness polling.
Guest code does not poll or write descriptors, or create one thread per print.
The OS wrapper joins the reactor before destroying any referenced string bytes.

A full queue makes the printing guest wait until the writer has emptied half of
it; no record is refused or lost. Only the synchronous host `main` can wait
here. Its region is the only one with output lanes, and a region with lanes
cannot be detached or attached, so scheduler carriers, actors and tasks never
reach this wait. The writer owns the time limit: if a reader leaves a record
unwritten for five seconds, the writer fails the output, `main` stops waiting,
later prints to that output return at once, and the run exits 1 with the rest
unprinted. A pager left paused for longer than that therefore still ends a
program that prints more than the pipe and the queue can hold.

Output errors fail the run in the same way. Shutdown rechecks the queue after observing completion so a final print cannot
be lost to a stale empty-queue observation.

Stdout and stderr may be a pipe, socket, terminal, `/dev/null` or regular file.
`O_NONBLOCK` has no effect on a regular file, so such a write can wait for the
disk. It waits on the output's own writer thread, never on a reactor or
scheduler carrier. This is the bounded I/O worker that atto-spec's
`language/stdio-channel-endpoints-v1.md` requires for redirected regular files.
The five-second stall limit covers readiness waits only, not a disk write
already in progress, so a hung disk can keep `main` waiting. The runtime restores stdout's file
status flags before returning from the root invocation. This initial transport
assumes exclusive ownership of stdout configuration during that invocation.

## Verification and remaining parity work

The Rust `native_class_string_parity` runner executes native programs and
compares exact output and status with Java when `--java-command` is supplied.
CTest registers release and ASan/UBSan variants. Cases cover the original
program, effect ordering, function arguments and returns, lazy expressions,
Unicode and NULs. Negative cases require rejection before any IR is emitted.
A C runtime test checks repeated region destruction, invalid handles, descriptor
and byte limits, failure recovery, regular-file and `/dev/null` output, a full
queue on each of these, a reader that never reads, and printing far more than
65,536 ints, bools, records and literals. `native_stdout_many_lines` does the
last from a compiled program.

This milestone does **not** establish full Spin parity. Strings currently require
a synchronous host `main`; actor, suspension and exception-frame integration
are rejected until their ownership and cleanup boundaries are lowered. String
fields, equality, typed arrays, and nested owning results have subsequent
native implementations; see [sum values and current lifetime limits](NATIVE_SCALAR_SUMS.md).
Mixed-type concatenation, unpaired UTF-16 surrogates and the full
standard-library API remain parity gaps. [Ordered locals](NATIVE_ORDERED_LOCALS.md)
admit scalar/sum slots, immutable records and scoped array owners after
statements. Mutable class owners and continuation-frame integration remain
unsupported.
Allocation and console I/O are visible to effect analysis and are not silently
admitted as allocation-free hard realtime work.
