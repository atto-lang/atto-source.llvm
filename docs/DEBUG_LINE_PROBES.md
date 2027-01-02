# Line breakpoints in compiled programs

`--emit-debug-probes` builds a program that a debugger can stop at any statement **while it runs**. The program is not restarted, recompiled or patched, and it contains no JIT.

```sh
atto-llvm shop.atto -o shop --emit-debug-probes --debug-agent=libatto_debug_native.a
ATTO_DEBUG=auto ATTO_DEBUG_BREAK=1 ./shop &
atto-debug attach pid:$! -c 'break shop.atto:12 where subtotal > 5000'
```

`libatto_debug_native.a` is built by `cargo build --release -p atto-debug-native` in [atto-debugger.rs](https://github.com/atto-lang/atto-debugger.rs). Without `--debug-agent` the program links empty hooks and runs normally.

`atto-llvm` writes executables for Linux x86-64 only. Elsewhere, pass `--emit-llvm` and link the result with clang, the runtime files and the agent; [demo 03 of atto-live-demos](https://github.com/atto-poc/atto-live-demos) has a script for macOS.

## How it works

Before each statement the compiler emits one relaxed load of a byte and a branch that is not taken. The agent inside the process sets that byte to arm the line. An armed line copies its visible variables to the stack and calls the agent, which decides whether to hold the thread.

| Emitted | Purpose |
| --- | --- |
| `__atto_dbg_armed` | One byte for each site |
| `__atto_dbg_image_v1` | The site table: function, file, line and readable variables of each site, and the SHA-256 of the source |
| A frame on each function's stack | The call stack, linked through a thread-local pointer |

[`runtime/debug_probes_v1.h`](../runtime/debug_probes_v1.h) defines the layouts. Without `--emit-debug-probes` nothing above is emitted.

## Limits

- `int` and `bool` variables only. Other values are not listed, rather than shown wrongly. At most 64 variables for each line.
- Values are copies. A debugger cannot change program state.
- Function entry is reported on the line of the function's first statement.
- Library functions linked from another file have no line sites. Their entry is listed on line 0.
- Functions of a module, and the `on_start` of an actor with `init`, are listed under the name the compiler gives them.
- **Deep recursion needs more stack.** A plain build can turn a tail call into a loop; a probed build keeps a frame for every call. A program that recurses very deeply can overflow its stack, and an actor has only 256 KiB.
- The supervised actor profile (`routine main`) has no hooks yet and is refused.
- `--select-arms-v1` is refused together with probes: it rewrites the program, so lines would not match your file.
- Programs that use signals, bounded float arrays, sequence indexes or the `borrow-default-v1` profile have no hooks yet and are refused.
- Other Atto compilers do not emit these tables yet.

## Cost of a probed build with nothing armed

User CPU time on an Apple silicon laptop that was busy with other work, so treat the numbers as rough:

| Program | Plain | Probed | Runs |
| --- | --- | --- | --- |
| Nested loop of integer arithmetic | 0.43 s | 0.45 s | 4 |
| Recursion over tiny functions, which a plain build inlines | 1.6 s | 7.5 s | 5 |

The second row is close to the worst case: each call keeps a frame, and its function is no longer inlined away. Use a probed build where you want to debug, not everywhere.
