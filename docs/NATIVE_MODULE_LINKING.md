# Native compile-time module linking

The host compiler now statically resolves relative module selections before
name/arity/effect/ownership checking and LLVM emission:

```ores
import module math from "./math";
pub fnc main(): int { return math.add(40); }
```

```ores
// math.ores
// The selected module name must match; an explicit `as` changes the local binding.
define module math as
  fnc delta(): int { return 2; }
  pub fnc add(int n): int { return n + delta(); }
end
```

Compile with the normal `oreslang-llvmc` or `scripts/compile-aot.sh`. The output
contains the reachable admitted function bodies. Removing the source files or
removing Java/Clang/the Ores compiler from PATH does not affect execution.
This is source-to-native compilation, not runtime import interpretation.

The linker parses each unit separately, resolves module-qualified calls against
that unit's selected public function/arity slots, and qualifies implementation
symbols before whole-program validation. Dependency-private functions get internal
LLVM linkage. Identically named helpers/classes in different units retain distinct
identities. Private class storage and synchronous scalar/class borrows inside a
module retain the existing native ownership proof; cross-module scalar reborrows
are checked after binding, with lexical argument evaluation order unchanged.

Imported units may spell their wrapper `define pub module math as ... end`.
Only public members are visible through `import module math`. A direct file
function or class import cannot select a member from a public wrapper.
The linked members use internal native symbols in ordinary hosted programs.
Existing relative-import source that uses the legacy wrapper continues to work.

`import namespace ints from "./ints.atto";` binds the public view of one relative
source file, so `ints.double(4)` calls its `pub fnc double`. An extension method is
called the same way, with the receiver first: `ints.is_even(n)`. The import does not
make `n.is_even()` available; only `import extension` does. If the file has a
`use namespace` header, the selected name must match it. A mixed list can name the
namespace too: `import (extension [a, b as c], namespace ints) from "./ints.atto";`.
An extension method can also have a class or struct receiver, if the file gets the
type with `import class` or `import type`. `(Point self)` lends the object for reading. `(mut self: Point)`
lends it for writing and needs a writable receiver; the qualified call is
`geo.grow(borrow! p, 1)`. The body sees only public members. Enum, record and
`geo.Point` receivers are not supported yet.

`import type Point from "./shapes.atto";` imports a struct. `import type` accepts only
structs and `import class` only classes. An imported file with a `use namespace` header
may declare classes and structs; the entry file may not yet. A file cannot extend a type
of its own namespace (`E_EXTENSION_OWNED`). A file without a header is in the namespace
of its folder, so it cannot extend a type from another such file beside it. Give one of
the two files a `use namespace` header to keep them apart.

```atto
define pub struct Point as int x; int y; end
val p = Point{y: 2, x: 40};
```

A struct has 1 to 16 `int`, `bool` or `string` fields, all public. It is stored like a class:
it is never copied implicitly, `take!` moves it, and `new Point(...)` is rejected. Each
field needs a value. Computed values must follow the declaration order, so that they run in
the order they are written. Generic structs and fields of other types are not supported yet.

Package selectors, `+` project-root paths and the `ns` and default spellings are not
linked for namespaces yet.

Synchronous hosted String code can use `replace_literal(needle, replacement)`.
The operation replaces disjoint byte spans in the original Unicode text, including
embedded NUL, and keeps the result in the caller's String region. An empty needle
or exhausted region makes the invocation fail. This path is available to ordinary
compiled programs and their linked functions.

Imports are canonical code-unit references, not textual include/replacement.
Repeated/diamond dependencies and same-file hard links are deduplicated; direct
self-imports, including symlink/hard-link aliases, fail. Declaration-only cycles
are admitted after graph collection. Observable `init` hooks are rejected until
once-only initialization ordering is lowered. Each requested module selection
must exist in its source file. Imported binding shadowing is explicitly unsupported
in this native slice and fails instead of changing call resolution.

Admission limits: 128 source files, 8 MiB aggregate source/read budget, 4,096
import edges and 32 recursive resolver edges. Files are opened nonblocking and
checked as regular files on the opened descriptor; FIFOs/devices are rejected.
UTF-8, NUL and target/capability directive checks cover dependencies as well as
the root. Relative `./`/`../` `.ores` paths (extension optional) are admitted.

The host linker also admits canonical `+/` project-root imports through the
nearest `.ores.pkg.toml`. This is intentionally a narrow fail-closed bootstrap,
not a general TOML/package resolver: the manifest must contain exactly one
top-level canonical `schema_version = "1"` marker; quoted/repeated/conflicting
schema keys, TOML multiline strings, `project.root`, missing/foreign manifest
symlinks, traversal/empty path segments, nested-package crossings and physical
symlink escapes are rejected. The selected source must remain below the physical
nearest package root. `pkg:`, bare/std/host resolution, runtime loading,
imported actors, module continuations and module initializer hooks remain
unsupported and fail closed. No partial LLVM IR is emitted when any dependency
is unsupported.

This does not yet compile Spin: exported class/method surfaces, String/Array
operations, typed HTTP capabilities, async continuations and OTel imports remain.
The native HTTP worker imports and calls `http_status.atto`; its state stays
in the actor heap, and public/private helper calls execute as native machine code
inside the admitted mailbox turn. HTTP formatting/routing are still adapter work.

`native_source_module_graph_execution` covers executable graphs, private/arity
checks, conflicting loans, physical aliases, unsupported sources/targets and
bounded admission. Positive binaries run with all source files hidden and an
empty toolchain PATH. Twelve shared-source programs additionally execute against
Java with the primitive-loan-copy fix in Java PR #1380. Native named value arguments
and explicit type arguments on imported generic calls are tested separately and
are **not claimed as Java parity** (those current Java qualified-call forms fail).
The same imported generic function is compared through inferred generic arguments.

## Hosted native socket actor

The LLVM hosted profile accepts a terminal
`return await socket.read_byte_async(30s);` in a
`pub suspends fnc on_message(NioConnection socket): int` handler.
The compiler builds a separate WAKE continuation and emits
`oreslang_actor_<Actor>_spawn_host_read(int fd)` for the trusted embedder.
The host lends a connected stream socket exclusively through physical join.
The actor receives one byte as an integer from 0 to 255, timeout as `-1`, or EOF
as `-2`. Transport failure follows the actor failure path.

The trusted host alone can call the generated constructor. Guest `spawn`,
arbitrary use or transfer of the connection binding, and Wasm and freestanding
targets are rejected. A STOP that wins before the WAKE claim leaves the
socket unread and retires the actor's suspended frame before supervisor
notification.

On macOS 26, the installed LLVM 20 ASan runtime can deadlock during its own
shadow-memory initialization, before guest main. A process sample confirmed that
failure; Clang 23 passed the affected sanitizer tests. Use a compatible sanitizer
toolchain (for example `-DORE_CLANG=/opt/homebrew/opt/llvm@23/bin/clang`) rather
than treating the initialization hang as an Oreslang runtime result.
