# core

`perf_policy.atto` is a pinned copy from
[atto-common-source](https://github.com/atto-lang/atto-common-source). Change it there;
`vendor/atto-stdlib/lock.json` names the version. `range.atto`, `types.atto`, `slice.atto`
and `iter.atto` belong to this compiler.

`slice.atto` has only the four number checks of the shared file. The sealed AOT profile
refuses a module in which any function uses arrays or `Option`, also when the program does
not call that function. The nominal compiler has the complete shared `slice`.

`stdlib/LIBRARIES.txt` lists the files that are built into the compiler. Programs import
them as `atto.core/<name>` or `core/<name>`.

The shared `iter` takes functions as parameters. The C++ compiler does not accept those
yet, so `iter.atto` has only the functions that work with positions. The nominal compiler
runs the shared `iter`.

There is no general `Slice<T>`, `Iterator<T>` or `Ordering` yet.
