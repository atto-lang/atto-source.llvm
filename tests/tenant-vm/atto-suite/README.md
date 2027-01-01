# Compiled `.atto` actors, from every host

`cases.tsv` says what real `.atto` programs answer when a backend runs them as tenants on the shared core
(`libtenantvm`). All hosts read this one table, so the same program behaves the same on all of them. `runner.c` is the
reference runner.

A runner takes a folder of guests, each in `atto_NAME` as `tools/tenant-vm/lower-guest` writes it, and `cases.tsv`. It must:

1. Load each guest with the SHA-256 from its `manifest.json`.
2. For each case: open a tenant, start one actor of that kind, and send the messages one after the other. An integer is
   sent as 8 bytes, little-endian, and comes back the same way. Then shut the tenant down and check why it ended.
3. Run every case again in 20 tenants each, all at the same time.
4. If the host has asynchronous turns, do step 3 with them too. Start all messages of a case whose answers are all
   integers before waiting for the first. Mail of one actor keeps its order.

Fail on a guest that is missing and on an unknown value; never skip a case. These guests are trusted test programs. The
attacks are in `../hostile-suite`.

## One command

Every host library also has a command that compiles an `.atto` file, starts one of its actors in a tenant VM of its own
process, sends it messages and prints the answers. `check-run-command.sh` runs each case of the table through it:

```sh
check-run-command.sh atto-tenant-run --core core/libtenantvm.so -- --compiler oreslang-llvmc   # .NET
```

The commands are `atto-tenant-run` (Rust: `native/tenancy` in atto-source.cranelift; .NET: `tools/Atto.Net.TenantRun`) and
`dev.atto.tenancy.TenantRun` (Java). They take the same arguments and print the same lines.
