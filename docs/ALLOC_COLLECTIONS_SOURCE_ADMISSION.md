# AttoLang LLVM alloc collections: source-owned candidate

This branch introduces **native-backend-owned .atto source** under
`stdlib/alloc/{bitset,linked_list,map}.atto`.

## Implementations

- `bitset`: `BitSet` uses owned 63-bit nonnegative words with arithmetic masks
  and exact boundaries, avoiding any assumption about native bit-shift lowering.
- `linked_list`: `IntLinkedList` stores a doubly-linked index graph in owned
  `Array<int>` values and recycles zeroed removed slots.
- `map`: `IntMap` uses an independent, bounded hash-bucket chaining design,
  including negative keys, replacement, deletion, slot reuse, and full-capacity
  rejection without mutation.

The current integer-specialized contract includes:
`new_bitset`, `len`, `get`, `try_set`, `clear_all`,
`count_ones`, `first_set`, `try_union_with`,
`try_intersect_with`; `new_linked_list`, `push_front`,
`push_back`, `pop_front`, `pop_back`, `front`, `back`,
`contains`, `remove_first`, `clear`, `to_array`;
and `new_map`, `capacity`, `get`, `get_or`,
`contains_key`, `try_insert`, `remove`, `clear`.

## Admission and unsupported boundaries

`bitset` and `map` compile and run natively, and programs can import them as
`atto.alloc/bitset` and `atto.alloc/map`. See also `docs/KEYED_INT_MAP_CANDIDATE.md`.

`linked_list` cannot be imported. It implements generic interfaces, and the C++ compiler
refuses that (`NATIVE_CLASS_INHERITANCE_UNSUPPORTED`). Once it compiles, add it to
`stdlib/LIBRARIES.txt` and make its guest expect exit 42.

The CTest `native_alloc_collections_real_guest` compiles, links and runs the guests in
`tests/fixtures/alloc-collections-v1`. It also checks that `linked_list`, an unknown
module, a path with `..`, and the map on two freestanding targets are refused without
any output.

The source implementations are independently owned by this compiler and
need not match Java's text or internal algorithm.
