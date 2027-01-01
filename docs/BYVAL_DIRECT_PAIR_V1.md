# Direct and automatic Pair arguments on SysV AMD64

The experimental LLVM profile accepts a root struct with up to eight `u32`, `i32`, `u64` or `i64` leaves and read-only, synchronous functions. It targets
`x86_64-unknown-linux-gnu` only. The ordinary compiler recognizes a struct-led module with at least
one explicit `byval` formal. On glibc Linux x86-64 use
`oreslang-llvmc tests/direct_pair_conditional.atto`. Cross-compilation
requires `--target=x86_64-unknown-linux-gnu`. Use `--check` alone for
source validation without output. These functions retain the
`atto_pair_` export prefix. Explicit `--library-profile=std` selects the same admitted hosted profile
as the default. The closed module imports no units. A hosted core profile,
freestanding targets and allocator-provider overrides are rejected.

The original experimental entry point remains available for comparisons
and modules containing only automatic read loans. Other ordinary modules
retain their existing compilation path. Mutable loans, private mutation,
and arbitrary mixed modules are outside this closed v1 profile.

Within this profile, `Point p` and `borrow! Point p` request read loans.
The compiler can carry both field values directly because the complete
layout is known, values have no identity or cleanup, and admitted bodies
cannot retain an address. `byval Point p` requires direct placement.
All three produce the same machine interface here. Do not infer this
equivalence for other layouts or ABIs.

## Reproduce the comparison

From the repository root with a built compiler and LLVM 17 or later, set
`COMPILER` to the path of `oreslang-llvmc` and run the following commands.

```sh
set -eu
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
source_file=tests/direct_pair_conditional.atto
sed 's/byval Point/Point/g' "$source_file" > "$work/implicit.atto"
sed 's/byval Point/borrow! Point/g' "$source_file" > "$work/explicit.atto"
emit() {
    "$COMPILER" --experimental-byval-ir-v1 x86_64-unknown-linux-gnu "$1"
}
emit "$source_file" > "$work/direct.ll"
emit "$work/implicit.atto" > "$work/implicit.ll"
emit "$work/explicit.atto" > "$work/explicit.ll"
cmp "$work/direct.ll" "$work/implicit.ll"
cmp "$work/direct.ll" "$work/explicit.ll"
llc -O2 "$work/direct.ll" -o -
sh tests/direct_pair_native.sh "$COMPILER" "$(command -v llc)"
```

In the [conditional example](../tests/direct_pair_conditional.atto),
`choose_x` returns the second point's x coordinate only when the entire
64-bit flag equals one. Both inputs remain unchanged. The test uses
1 and 4294967297 to detect unintended truncation.

## Limits and regression checks

- Zero to nine leading scalar arguments may precede one or two aggregates.
  Three through eight words use stack argument slots in their entirety.
  For two-word aggregates the first pair fits in registers through four preceding scalars. Both
  pairs fit through two. Otherwise an entire pair goes in argument stack
  slots. The LLVM stack-copy attribute alone does not prove placement.
- Only the first pair can be rebound, at most once at entry, to the
  second pair. A pure scalar equality guard is permitted. Imperative
  blocks use `if ... do ... fi`.
- Functions can appear in any order. Direct and indirect recursion, even in
  unused exports, fail with `E_BYVAL_CALLEE` before IR emission.
  Either live loan can supply any aggregate argument, including repeated
  or reversed arguments. Rebinding the first leaves the second readable. Multiple read loans confer no mutable access.
  [The forwarding example](../tests/direct_pair_loans.atto) also calls
  ordinary scalar helpers with one to nine u64 inputs. Their arguments
  may be u64 inputs, decimal literals or projections of either live loan.
  Helpers use the same export prefix and checked arithmetic.
  At a read argument, `copy! p` lends a temporary through the call. The
  integer-only layout, absence of drop work and no-escape restrictions
  make that copy unobservable. It requires no guest heap, allocator provider
  or hosted service. `copy!!` remains outside the profile. Neither spelling
  is a formal modifier.
  The profile excludes general expressions, field mutation, ownership
  transfer, escaping references, methods and separate Atto modules.
- The native test compares complete IR across 36 generated or checked-in
  modules with two alternative loan spellings each. It validates ABI
  behavior across register and stack forwarding against an independent C caller at O0 and O2. Identical IR
  establishes equivalence within this profile. Two more comparisons
  cover a struct named `rebind`. For this type, `rebind p` declares a
  fixed binding and `rebind rebind p` permits local reassignment.

## Nested pairs and sums

[The sum example](../tests/direct_pair_sum.atto) combines ordinary and
direct read loans. Define helper structs before use, with the root last.
The profile accepts up to 16 distinct nonempty structs, four nesting
edges and up to eight leaves per layout. Only the final root is a parameter type.
Each leaf has its natural 4- or 8-byte alignment. The root must be 8-byte aligned and occupy at least 16 bytes. Interior padding and tail padding are rejected at every level. Placement uses the number of 8-byte slots. Two consecutive 32-bit fields can share a slot on little-endian x86-64. A projection must reach a
leaf. Forward and recursive layout references are rejected.

A return can add or multiply field projections, leading scalar inputs or calls
to read functions. Each operand runs once in source order.
Multiplication binds more tightly than addition. The [distance example](../tests/direct_pair_distance.atto) computes the sum of two squares.
The result type selects signed or unsigned checked arithmetic. Overflow in either
operation traps. Each field and helper result must match the declared result
type exactly. Prefix parameters and scalar helper arguments remain `u64`.
The compiler rejects implicit width or signedness conversions with `E_BYVAL_TYPE`. The native peer exercises
the exact maximum and an overflowing sum at O0 and O2.

## Comparing call costs

Run `sh tests/direct_pair_benchmark.sh "$COMPILER" "$(command -v llc)"`
on Linux x86-64 with GNU objcopy. This compares the three source modes
for a two-word register argument and an eight-word stack argument.
The same explicit anchor selects the aggregate profile for all three.
Each independent C caller links without LTO and verifies its checksum.
The script checks nonempty machine text and identical IR and text bytes.
It reports the median of seven two-million-iteration loops per mode after
one warm-up. Each iteration includes preparing the argument, the external
call, checked addition and checksum accumulation. Timings are observations
on that host. They do not measure a pointer-only baseline, and the test
places no threshold on execution time.
