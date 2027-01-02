# Compiled `.atto` actors, from every host

`cases.tsv` says what real `.atto` programs answer when a backend runs them as tenants on the shared core
(`libtenantvm`). All hosts read this one table, so the same program behaves the same on all of them. `runner.c` is the
reference runner.

A runner takes a folder of guests, each in `atto_NAME` as `tools/tenant-vm/lower-guest` writes it, and `cases.tsv`. It must:

1. Load each guest with the SHA-256 from its `manifest.json`.
2. For each case: open a tenant, start one actor of that kind, and send the messages one after the other. An integer is
   sent as 8 bytes, little-endian, and comes back the same way. `hex:` is followed by all bytes of a message or a reply, two
   digits each. Then shut the tenant down and check why it ended. Its usage
   then has at least one restart for each `ActorRestarted` answer, one terminated actor if an answer is `ActorTerminated`
   and otherwise none, and no live actors.
3. Run every case again in 20 tenants each, all at the same time.
4. If the host has asynchronous turns, do step 3 with them too. Start all messages of a case whose answers are all
   replies before waiting for the first. Mail of one actor keeps its order.

`typed-cases.tsv` has the same columns, for actors with typed messages: classes, enums, arrays, options and more. A guest is one
of these if it has an `actors.json` next to its manifest. Then messages and answers are JSON, and `init:` comes before the JSON
array with an actor's arguments. An answer without bytes is `empty`. Turn JSON into messages with `ores_vm_c_to_frame`, and
replies into JSON with `ores_vm_c_from_frame`, so that it looks the same from every host. `hex:`, `bytes:` and `empty` mean the
same as in `cases.tsv`. `atto-nominal-wasm` of atto-source.rs compiles those guests. CMake builds them with
`-DTENANT_VM_TYPED_COMPILER=FILE`.

Fail on a guest that is missing and on an unknown value; never skip a case. These guests are trusted test programs. The
attacks are in `../hostile-suite`.

`../assembly/cases.tsv` is a third table with the same columns, for AttoAssembly programs. It is experimental, so it runs only
with `-DTENANT_VM_ASSEMBLY=ON`. `../assembly/README.md` says more.

## One command

Every host library also has a command that compiles an `.atto` file, starts one of its actors in a tenant VM of its own
process, sends it messages and prints the answers. `check-run-command.sh` runs each case of the table through it:

```sh
check-run-command.sh atto-tenant-run --core core/libtenantvm.so -- --compiler oreslang-llvmc   # .NET
ATTO_SUITE_CASES=typed-cases.tsv check-run-command.sh atto-tenant-run -- --typed-compiler atto-nominal-wasm
```

If the build wrote an `actors.json`, the command takes and prints JSON as the typed table does. It turns all messages into
frames before it sends the first, so one bad message is exit status 2 and nothing has run. It takes no `hex:`, so the cases
that have it are only for the runners.

The commands are `atto-tenant-run` (Rust: `native/tenancy` in atto-source.cranelift; .NET: `tools/Atto.Net.TenantRun`) and
`dev.atto.tenancy.TenantRun` (Java). They take the same arguments and print the same lines.
