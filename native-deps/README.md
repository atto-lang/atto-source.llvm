# Native AOT preview for Linux

The C++ compiler has an opt-in Linux entry point. Run
`oreslang-llvmc --native-dep-v1 regular PACKAGE SYMBOL SHA256 FILE.atto`
to emit LLVM IR. This closed profile accepts ASCII source up to 256 KiB
and rejects extra arguments, symlinks and tenant builds. The JS reference
accepts UTF-8, so the differential corpus uses their common ASCII subset.
The frontend resolves one native import, two i64 literals or a Bytes parameter, and a single
return call. The emitter embeds the approved package, export, image digest
and checked operands in LLVM IR. The linked launcher rechecks the host's
grant and replaces itself with the package manager. That manager revalidates
the local graph before starting the sealed helper. The process prints the
i64 result on success and returns a separate status code.

Use Node 22+, LLVM 19 llc, C and C++17 compilers and the following checkouts.

- atto-source.js PR 1387 with lowerNativeMain and native-host.node.mjs
- atto-package.rs PR 6 built with cargo build --locked --release
- atto-native-deps-abi.c PR 2 built with make archive

Run from this repository with absolute paths.

```sh
LLC=llc-19 sh native-deps/check.sh \
  /absolute/atto-source.js/src/compiler.mjs \
  /absolute/atto-package.rs/target/release/atto-package \
  /absolute/atto-native-deps-abi.c
```

The test derives a digest from its local fixture only. In deployment, use a
trusted digest for the target. Keep the frontend, launcher, arguments, project
snapshot, helper, system libraries and store under host control. Tenant VMs
must never receive executable access. AOT execution is a blocking process
replacement for a standalone main. There is no actor scheduler integration,
general shared-library sandbox, or compiler ownership proof for C internals.

check.sh builds the same C++ entry point in isolation and compares its IR
byte for byte with the JS emitter before assembling the C++ output. Set
ATTO_LLVM_DRIVER to the built compiler to exercise the full executable.
The isolated test does not establish a full compiler build.

## Persistent cross-process test

Build the ABI checkout with make persistent. Use the same three absolute
paths as check.sh with check-persistent.sh. The script installs the pinned
archive_store adapter into a fresh store, runs each operation in a new helper,
and checks that the LLVM and Node implementations can read each other's rows.
The private working directory is provided by the host. The Node adapter uses
its workDir setting. No file path or connection handle comes from guest code.

On Linux x86-64 set ATTO_FORGE_DRIVER to the absolute path of the Forge
native driver to assemble and run a third independent guest. Forge reads
the first two rows, writes a third, and both LLVM and Node verify its bytes.
The compiler profiles accept a single scalar or byte call per program. Durable data
survives helper exit. Connection handles do not.

### Binary input on Linux

```atto
import store from "native:archive_store";
pub fnc main(Bytes payload): int { return store.append_bytes_blocking(payload); }
```

Compile with the matching export and link against the updated launch.c.
From a trusted private working directory run the following command.

```sh
./guest regular archive_store append_bytes_blocking "$hash" "$manager" "$manifest" "$helper" "$store" 3 < three-bytes.bin
```

The final argument is the canonical decimal byte count (0 through 16777216).
The helper checks for exact input and EOF. The archive accepts up to 1 MiB.
The LLVM repository's native-deps/check-persistent.sh exercises fresh readers
and writers, including Forge when ATTO_FORGE_DRIVER is set.

## Native archive session preview

The opt-in Linux command accepts the ASCII subset of Node's archive-session-v1.
A scalar or raw byte grant cannot select this mode. Supply an independently
approved digest and trusted host arguments. Never expose the compiler flag or
the linked executable to a tenant. The tenant-only driver build refuses it.

```atto
import store from "native:archive_store";
pub fnc main(Bytes payload): int {
  const db = store.open_blocking();
  defer db.close();
  const stmt = db.prepare_verify_blocking();
  defer stmt.close();
  const int row = db.append_blocking(payload);
  return stmt.verify_blocking(row, payload);
}
```

Invoke the compiler with
`--native-session-v1 regular archive_store session_blocking HASH SOURCE.atto`.
Link the emitted object against the matching atto-source.llvm native-deps/launch.c
and its adjacent session.h. Run the linked executable from a private 0700 working
directory with arguments
`regular archive_store session_blocking HASH MANAGER MANIFEST HELPER STORE LENGTH`.
All four paths must be absolute. The installed archive_store image must support
the requested operations. Supply exactly LENGTH raw bytes (0 through 1048576)
on stdin followed by EOF. The executable prints one signed integer on success.

The compiled operation sequence includes at most 64 calls and a scalar result.
Only one statement can be live. Explicit closes and reverse-order scope cleanup
never replay a write. A deadline or broken worker stream can leave commit status
unknown. The Linux launcher uses one 15-second budget for input, calls and
teardown. Use sh native-deps/check-session-driver.sh for isolated driver tests
and atto-platform-conformance/native-session-v1 for the real SQLite worker.

## One-shot Bytes results

Use the existing Linux compiler entry with an explicit final signature.

```sh
oreslang-llvmc --native-dep-v1 regular reverse reverse_blocking "$digest" \
  "$source" 'bytes->bytes' > main.ll
llc -filetype=obj -relocation-model=pic main.ll -o main.o
cc main.o native-deps/launch.c -o guest
./guest regular reverse reverse_blocking "$digest" "$manager" "$manifest" \
  "$helper" "$store" "$lock" 3 < input.bin > frame.bin
```

Only the trusted regular host supplies the arguments. Use absolute paths,
the ABI 1.2 native lock described in atto-package.rs, and a private working
directory. The byte-returning signature requires a Bytes parameter and
return type. Existing invocations still require integer returns. The guest
rechecks the runtime grant and execs the manager with an empty environment.
The outer host must bound execution, require exit zero and validate a
single little-endian u32 length (at most 1048576) and exactly that many
bytes through EOF before publishing anything. Close stdin after sending
exactly the declared input. Never run this entry under tenant permissions.
See atto-platform-conformance/native-buffer-v1 for compiled guest tests.

### Compiler-only buffer checker

Hosted emitters can check the same complete call as the LLVM IR frontend.
Build the standalone tool or a checker object from this repository.

```sh
c++ -std=c++17 -Isrc/main/cpp native-deps/buffer-check.cpp -o buffer-check
c++ -std=c++17 -Isrc/main/cpp -DATTO_BUFFER_LIBRARY -fPIC -c native-deps/buffer-check.cpp -o buffer.o
sh native-deps/check-buffer.sh
```

The tool accepts the exact command above with an absolute .atto file.
Success writes one ASCII line containing the signature, package, symbol
and digest separated by single spaces. Require an exact match including
the final LF and successful exit. The object exports
`extern "C" int atto_check_buffer_v1(int, const char *const *) noexcept`
with the same arguments including argv[0] and zero on success. Both
interfaces validate the complete source through EOF before emission.
Neither reads a manifest nor opens a native image. Keep host tools out
of tenant builds. Defining ATTO_TENANT_ONLY rejects all requests.
