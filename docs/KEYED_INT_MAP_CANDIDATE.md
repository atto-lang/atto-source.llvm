# LLVM IntMap keyed comparison

`stdlib/alloc/map.atto` comes from the shared library (`atto-common-source`), so change it there. It is an integer map, not generic Map support, and it needs an explicit allocator provider. Comparisons visit live entries only and do not allocate.

## Native status

LLVM's nominal compiler runs the shared map. This C++ compiler compiles and runs it too. These guests link the record, string and array runtimes and exit 42 at `-O0` and `-O2`:

- `tests/atto_libraries/llvm_alloc_map.atto`: every value returned by `try_insert`, `get` and `remove`, plus capacity and slot reuse. It runs in the CTest `native_atto_libraries_v1`.
- `tests/atto_libraries/llvm_alloc_map_keyed.atto`: the two-map predicates. It runs in the same test.
- `tests/fixtures/alloc-collections-v1/map.atto` and `map-keyed.atto`, and the two `map-keyed-native-*` variants, which spell out the owner type as `map.IntMap`.

`try_insert` returns `Result<Option<int>, String>`: `Ok(None)` for a new key, `Ok(Some(previous))` for a replaced value, and `Err("CapacityExceeded")` when the map is full.

`IntMap` implements `collection.Bounded` and `collection.Clearable`. The compiler checks this and calls the class directly; see `stdlib/README.md` for which interfaces it accepts.

## Nested Option and Result

The C++ compiler supports one nested level with a scalar inner payload, such as `Result<Option<int>, String>` or `Option<Option<int>>`. Queries, `unwrap` and `expect` work on the outer value. These stay rejected:

- a second nested level, a class inside the inner value, and `Result<_, Error>` at either level;
- `unwrap_or` and `match` payload bindings on the outer value;
- nested values in a program with actors;
- the `name: Option<Option<T>>` spelling of a local, which has its own diagnostic. Write the type first.
