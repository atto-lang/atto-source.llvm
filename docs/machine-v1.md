# Checked state-machine scalar exports

Use a trusted host build of atto-lang/atto-common-source at
8600b5da1e04c62ebdf82bbeb86e46ad56d4ede6. From the LLVM repository:

```sh
common=/absolute/path/to/atto-common-source
dir="$common/shared/state_machine_v1"
g++ -std=c++20 "$dir/portable.cpp" -o "$dir/checker"
cargo build --offline --bins
cargo build --offline --manifest-path frontend/Cargo.toml --bin attoc
target/debug/atto-llvm --machine-v1 "$dir/checker" < "$dir/join.atto" > order.ll
frontend/target/debug/attoc --machine-v1 "$dir/checker" < "$dir/join.atto" > order.wasm
sh tests/machine-v1.sh "$common"
```

The host CLI accepts guest source on standard input and writes exactly one
artifact on success. The LLVM alias attoc-llvm uses the same path. Both
targets export entry with one to four signed i64 arguments and an i64 result.
The shared checker enforces ownership, typestate and terminal projections
before the Rust backend lowers a bounded postorder expression. The compiler
validates arity, slots, stack discipline, operation count and version before
emission. The checker is a trusted build dependency like the linker. Never
let guest input choose its path. Shape checks cannot certify its semantics.

This explicit mode handles the common scalar profile only. It does not
change ordinary source admission, execute actor transitions or enable
subprocesses inside a browser guest. The test script uses LLVM 19 and Node
to execute compiler output and checks semantic rejections on both paths.
