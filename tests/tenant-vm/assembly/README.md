# AttoAssembly programs in tenant VMs

EXPERIMENTAL. AttoAssembly is not an approved format for untrusted code. Hosts run these guests only as reviewed code, as they do
all guests today.

`tools/tenant-vm/lower-assembly` validates AttoAssembly programs (version 3 to 9), compiles them with the Cranelift or the LLVM
compiler, and writes the same folder as `lower-guest`: a guest library and `manifest.json` with its SHA-256. No host needs new code
to load it.

```sh
cargo build --release --manifest-path tools/tenant-vm/lower-assembly/Cargo.toml
atto-lower-assembly counter.hex sum.hex --backend cranelift --out guests/atto_programs
```

Each program is one actor kind, numbered from 0. A message and a reply are four bytes, an i32 in little-endian order. From version 7
a program may use eight bytes, an i64, instead. The two `atto_` programs are version 7, and come from the `.atto` files beside them:

```sh
cargo run --manifest-path nominal/attoassembly/Cargo.toml -- atto_counter.atto -o FOLDER   # in atto-source.rs
```

`cases.tsv` is for the runners of `../atto-suite`, in every host. Build one folder from `counter`, `sum`, `divide`, `load`,
`calls`, `parent`, `overlap`, `atto_counter` and `atto_gate`, in that order, as `GUESTS/atto_programs`. Then run the table with each compiler's folder.
CMake does this with `-DTENANT_VM_ASSEMBLY=ON`.

Version 8 has messages of several words, references in them, and a step that starts an actor. `cases-v8.tsv` is its table, for
the same runners. Each `.atto` file in `v8` is a guest of its own, `atto_v8_NAME`, built from `NAME.0.hex`, `NAME.1.hex` and so on.
`torn_start_test.cpp` kills turns at any point of a start step and checks that no actor ever shows half of one.

Version 9 has strings and arrays. They follow the words of a message or a reply, and a word says where one starts and how long it
is. `cases-v9.tsv` and `v9` are as for version 8. The table also has messages that no compiler makes, whose strings and arrays are
outside the message. A program from `.atto` fails on those before it uses them. `torn_state_test.cpp` kills turns while they write
a state of 24 KB and checks that no actor ever keeps a part of it.

Before it writes a library the tool checks it as `lower-guest` does: imports, writable variables, thread-local storage and
instructions that no guest needs. What it does not check in the machine code:

- that the mask on each memory access is there. The compilers put it there, and the cage still holds without it.
- where indirect calls go. The format has none, and the compilers use them only for the host's own table.

Cranelift compiles for the processor it runs on. Build on the same kind of processor as the host's. `artifact_key` in the manifest
differs if the processor's features do.

The attacks on other tenants are in `tests/tenant_vm.rs` of atto-assembly-conformance.
