# The environment in native programs (`std.env`)

The shared file `atto.std/env`, and constants such as `define const string host = std.env.read_env("API_HOST");`, use two
operations of the native runtime (`src/main/cpp/oreslang/runtime/AttoSourceEnvV1.h`):

| Operation | What it gives |
| --- | --- |
| `atto_source_env_state` | Whether a variable is set, is not set, may not be read, or has no valid name. |
| `atto_source_env_text` | The value, or the empty string if there is none to give. |

Neither fails. What a program sees as an error is decided in its own code: `std_env.get` reports a variable that may not be
read, and a constant is then the empty string.

## Permissions

A program reads nothing unless its command line allows it:

```sh
./program --allow-env=API_HOST,APP_* --deny-env=APP_SECRET
```

Each option takes names, and `APP_*` is every name that starts with `APP_`. Without a list it means every variable. A deny
wins over an allow.

A name has letters, digits and `_`, does not start with a digit, and has at most 128 characters.

## The copy made at the start

The runtime copies the allowed variables before the program runs, and never looks at the environment again. So every read
gives the same value, and all threads can read at once. It does not look at the value of a variable that is not allowed.

Bytes that are not valid UTF-8 become U+FFFD, one for each broken sequence. If a name occurs twice, the first value counts.

A process that hosts saved actors (`docs/SAVED_ACTORS_V1.md`) passes the same options to `atto_saved_open`. Its first host
makes the copy, and opening another with different environment permissions fails.

A program that does not read the environment contains none of this: `scripts/build-native-source-cli.sh` looks at the
compiled program.

`native/src/host_env_snapshot_v1.c` is a separate piece for embedders. It refuses the whole environment if one value is
longer than 16 KiB or is not UTF-8, which a program must not do when it starts.

## Tests

The programs are in `tests/fixtures/env-v1` of atto-source.cranelift. They run on this runtime, also with the address and
thread sanitizers.
