# Files in native programs (`std.fs`)

`await fs.read_text(path)` and `await fs.write_text(path, text)` of the shared file `atto.std/fs` use these operations of
the native runtime (`src/main/cpp/oreslang/runtime/AttoSourceFilesV1.h`):

| Operation | What it does |
| --- | --- |
| `atto_source_fs_read_text` | Reads a whole file of at most 1 MiB, which has to be valid UTF-8. |
| `atto_source_fs_write_text` | Replaces a whole file, or makes it. If it fails, nothing has changed. |

Only the library file may call them. The compiler refuses other callers.

## Permissions

Paths are beneath the folder in which the program was started. A program reads and writes nothing there unless its
command line allows it:

```sh
./program --allow-read=data,settings.txt --allow-write=out --deny-read=data/private
```

Each option takes folders and files, separated by commas, and `.` is the whole folder. `--allow-write`, `--deny-read` and
`--deny-write` without a list mean everything. A deny wins over an allow. The kernel keeps every path beneath the folder,
so `..`, symbolic links and other file systems are refused, and so are files with a second hard link.

`--allow-read` also allows `fs.open_text_tail`, as before, but for exactly the named files.

The path checks and the error names are those of the file service for a TenantVM
(`src/main/cpp/oreslang/runtime/AttoHostFileTextV1.hpp`).

## Waiting

One thread of the program does all reading and writing, in the order of the requests. It starts with the first request.
No carrier waits for a disk. If a task is cancelled while its write has not begun, the write does not happen. The same is
true if an actor starts again, or a task scope fails, while it waits for a file.

With an order chosen by `atto test --race`, the operation happens within the turn, so that a run can be repeated.

A program that does not use `std.fs` contains none of this: `scripts/build-native-source-cli.sh` looks at the compiled
program.

## Tests

The programs are in `tests/fixtures/files-v1` of atto-source.cranelift. They run on this runtime, also with the address and
thread sanitizers. `tests/tenant-vm/files_test.cpp` tests the same checks for tenants.
