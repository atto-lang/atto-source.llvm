# Conformance tool

Runs the contracts in `contracts/v1` and `contracts/assert/v1`. It replaces the Python runners
that used to sit next to them.

```sh
cargo test --locked --manifest-path tools/conformance/Cargo.toml
cargo run --locked --manifest-path tools/conformance/Cargo.toml -- COMMAND [OPTIONS]
```

| Command | What it checks | Needs a compiler |
|---|---|---|
| `admission` | the compiler accepts and refuses the programs in `contracts/v1/cases.json` | yes, except `--validate` |
| `semantics` | results and diagnostics of `contracts/v1/semantics/cases.json` | yes, except `--validate` |
| `compare` | the `semantics` reports of two backends | no |
| `metamorphic` | pairs of programs that must give the same result | yes, except `--self-test` |
| `trace-validate` | recorded actor traces | no |
| `trace-probe` | traces written by `oreslang-actor-trace-test` | that program |
| `smoke` | three small programs, with digests of every file used | yes |
| `library` | the guest programs of the compiler's own library, in `tests/atto_libraries` or `tests/fixtures/alloc-collections-v1` | yes |
| `assertions` | the scalar `std/assert` cases | no |
| `branches` | the reported control-flow graph of a branch on a constant, and the guest | yes |

Run it without a command to see the options. Exit status 0 means passed, 1 means a required case
failed, and 2 means the run itself is broken.

`src/schema.rs` implements the JSON Schema keywords that these contracts use. It refuses a schema
with any other keyword.
