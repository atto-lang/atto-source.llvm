# Native SoA checksum guest

`examples/dop-cache/soa-int-update.atto` keeps positions and velocities in two
`Array<int>` columns of 32,768 rows, runs 10 update sweeps and checks the result.
The program exits 0 only when:

- the checksum is `sum(0..32767) + 32768 * 2 * 10 = 537509888`;
- row 0 is 20 and row 32,767 is 32,787;
- the last velocity is still 2.

A native `Array<int>` holds at most 65,536 elements, with 262,144 reserved in
total, so do not grow the columns past that.

## Run it

```sh
ORESLANG_LLVMC=/absolute/path/oreslang-llvmc CLANG=clang \
  bash scripts/verify-dop-atto-aot.sh
```

The script compiles the source to LLVM IR, checks the IR for GC use, links it with
Clang and runs it. A missing tool, a timeout or a wrong result is a failure.
`scripts/test_verify_dop_atto_aot.py` tests the script itself.

## Workflow

`.github/workflows/dop-atto-soa-native.yml` has separate `checkout-head`,
`compile-guest` and `execute-guest` steps, which are the names the DOP receipt
check in platform-conformance expects. It pins the program at blob
`41a94f42a09587312c55892d85ceb618a374481f` and also runs a copy with a wrong checksum, which must exit 1.

## Limits

The program uses two separately allocated columns. It does not show
compiler-chosen layouts, actor-owned storage, parallel tasks or GPU use, and it
is not a benchmark.
