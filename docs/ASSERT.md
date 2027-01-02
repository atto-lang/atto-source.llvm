# Core assertions

> **LLVM status:** this page describes the shared source and its contract. The
> LLVM compiler refuses `import module Assert from "std/assert";` before it writes
> any IR, so the example below runs on Java only.

Import the source-owned module with `import module Assert from "std/assert";`.

| Predicate | Meaning | Failure-producing counterpart |
| --- | --- | --- |
| `equal(Any a, Any b)` | Language `eq` equality | `equal_throws(a, b)` |
| `not_equal(Any a, Any b)` | Language `neq` inequality | `not_equal_throws(a, b)` |
| `same(Any a, Any b)` | Language `is` identity | `same_throws(a, b)` |
| `true(bool actual)` | Value is true | `true_throws(actual)` |
| `false(bool actual)` | Value is false | `false_throws(actual)` |

Predicates return bool without failing. Counterparts return true on success and
produce an ordinary runtime failure on mismatch. `Assert::fail(String message)`
unconditionally produces an ordinary failure with the supplied message.
Equality follows the language operators; this module does not introduce recursive
collection comparisons or approximate numeric comparisons.

```atto
import module Assert from "std/assert";

trap fnc check_value(int actual): bool {
  return Assert::equal_throws(actual, 42);
}

pub fnc main(): void {
  val Option<bool> good = check_value(42); // Some(true)
  val Option<bool> bad = check_value(7);   // None
  stdio.println(good.is_some());
  stdio.println(bad.is_none());
  return;
}
```

`trap` may modify a callable or prefix one call, as in
`const result = trap Assert::equal_throws(10, 20);`. It wraps normal
returns in Some and ordinary runtime failures in None, without retaining error
detail. Untrapped assertion failures retain the message and can be caught by
ordinary try/catch. Panic, cancellation, process termination, and capability or
permission denials must bypass trap: they are not assertion mismatches.

The source module uses `rt fail(String message): void`, a general runtime failure
operation. The host only transports that failure; predicates and messages live in
AttoLang. This operation deliberately does not enable the reserved `throw`,
`raise`, `panic`, `recover`, or proposed `throws` syntax or typed error effects.
`true` and `false` may name declared callables and qualified members; bare boolean
literals retain their existing meaning. Call these functions through `Assert`.

The LLVM repository carries the same `stdlib/assert.ores` source. Its scalar
cases are in [`contracts/assert/v1`](../contracts/assert/v1/README.md) and are
checked by the `assert_scalar_contract_v1` CTest. Running them natively still needs
`Any` arguments and `rt fail`.
