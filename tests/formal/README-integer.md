# Proofs of the integer division code that the compiler emits

`integer_proof.rs` reads the LLVM IR of one function, refuses any shape that it does not know, and has Z3 prove the rest. It covers `Integer.rem`, `Integer.mod` and `Integer.div_trunc`. It needs only rustc and z3.

```
tests/formal/run_native_rem_mod.sh COMPILER AUDITOR
tests/formal/run_native_division.sh COMPILER AUDITOR
```

Both runners first test the checker on handwritten IR. Then they compile a fixture and prove the IR that the compiler emits; they do not fall back to the handwritten IR. clang checks the whole emitted module first. Last, they build programs through the audited AOT driver at O0 and O2 and run them.

## What is proved

| | `rem` | `mod` | `div_trunc` |
|---|---|---|---|
| The program stops exactly when | the divisor is 0 | the divisor is 0 | the divisor is 0, or the smallest `int` is divided by -1 |
| LLVM's instruction never gets operands that it does not allow | yes | yes | yes |
| The divisor is unchanged | except -1, which becomes 1 | except -1, which becomes 1 | always |
| The result is | the remainder | the Euclidean remainder, in range | the quotient |
| Queries that must be unsat | 4 | 6 | 3 |
| Reachability checks that must be sat | 3 | 3 | 2 |

Any other answer from the solver fails.

## Testing the checker

| | correct code proved | wrong code found by Z3 | code refused by the reader |
|---|---|---|---|
| `rem` and `mod` | 2 | 5 | 27 |
| `div_trunc` | 4 | 3 | 16 |

The checker also refuses five solver replies that are not a full list of plain answers, such as `unknown`.

## What is not proved

The proof trusts Z3 and LLVM's meaning of `srem` and `sdiv`, and the range of `srem`. It does not cover the trap intrinsic itself, the rest of the program, optimization, machine code, guest `Result` and `Error`, or actors. Review the assumptions about layout and attributes before using it as a general proof gate.

The compiler names the private function `atto.remainder`, because `remainder` is also a C library function.
