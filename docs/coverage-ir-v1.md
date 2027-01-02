# Coverage IR (v1)

`oreslang-llvmc --coverage-ir-v1 SOURCE.atto UNIT MAP.json > OUT.ll` emits the
ordinary host IR plus one counter per hook of
[atto.tool-hooks.v1](https://github.com/atto-lang/atto-common-source/blob/main/docs/TOOL_HOOKS_V1.md).
The counters are compiled in ahead of time; no JIT is involved.

| Hook | Site key |
| --- | --- |
| function entry | `<name>/<arity>` |
| statement | `<fn>/site/<n>` |
| `if`, `elif` or `else` arm | `<fn>/g<n>` |
| missing `else` | `<fn>/coverage/<n>` |

`MAP.json` is an atto-coverage v1 map with source lines and columns. Its sites
are sorted by key, and site `i` is counted by element `i` of the exported array
`int64_t atto_cov_counters_v1[]`. An existing map is never overwritten.

To run a guest and record its counters:

```sh
oreslang-llvmc --coverage-ir-v1 main.atto main.atto main.map.json > main.ll
atto-coverage run-native cov.sqlite main.map.json main.ll --cc clang
```

Use a clang at least as new as the LLVM this compiler was built with. Programs
that print or use strings or arrays also need the runtime objects
(`--link NativeString.o`, and so on), as in an ordinary build.

- Counters are updated atomically and stop at 4,294,967,295. Threads that reach
  the limit together can pass it by at most one each. They never wrap.
- Each build removes the counters again and fails unless the result is exactly
  the ordinary IR. Ordinary output does not change.
- Code after a statement that never falls through is not emitted. Its sites stay
  in the map and read zero.
- Site keys, kinds and positions are those of atto-source.rs.

One source of plain functions is supported, including loops, strings, arrays and
printing. Actors, classes, modules, imports, generics, tasks, `defer`, `throw`,
`match`, `if` expressions, expression bodies and empty `else` arms fail with
`E_COVERAGE_UNSUPPORTED`, and nothing is written. The planner also checks its
result against the source tokens: a control keyword it cannot account for is an
error, not a missing site.

`--instrument-capabilities` prints the capability manifest. Coverage is level L1:
the backend has no error or cleanup hooks, which L2 needs.
