#!/bin/sh
# Compile one synchronous .atto program, with classes, to a native executable.
#   scripts/compile-nominal-aot.sh ATTO_LLVM SOURCE OUTPUT
# ATTO_LLVM is the binary built from nominal-compiler/Cargo.toml. CC must be a clang whose
# LLVM is at least as new as the emitted IR needs (22 works; Apple's clang does not).
# The program prints main's value, or ends with it as its exit status if it waits or asks the host
# for something. A checked guest failure exits 1.
# Set ATTO_RUNTIME_OBJECTS to a directory to keep the compiled runtime between runs.
# SANITIZE=1 builds the program and the runtime with address and undefined-behaviour checks.
set -eu
[ "$#" -eq 3 ] || { echo "usage: $0 ATTO_LLVM SOURCE OUTPUT" >&2; exit 2; }
include=$(cd "$(dirname "$0")/../src/main/cpp" && pwd -P)
cc=${CC:-clang}
# The compiler does not follow links, and macOS puts temporary files behind one.
work=$(cd "$(mktemp -d)" && pwd -P)
trap 'rm -rf "$work"' EXIT
source=$2
# A file import needs a package. A program outside one becomes its own.
in_package() {
    directory=$(cd "$(dirname "$1")" && pwd -P)
    while [ ! -e "$directory/.atto.pkg.toml" ] && [ ! -e "$directory/.ores.pkg.toml" ]; do
        [ "$directory" != / ] || return 1
        directory=$(dirname "$directory")
    done
}
if grep -Eq '^import .*from ["'"'"']\./' "$source" && ! in_package "$source"; then
    mkdir "$work/package"
    cp "$(dirname "$source")"/*.atto "$work/package/"
    printf '[package]\nname = "program"\nversion = "0.0.0"\n' > "$work/package/.atto.pkg.toml"
    source=$work/package/$(basename "$source")
fi
source=$(cd "$(dirname "$source")" && pwd -P)/$(basename "$source")
flags="-O1 -pthread"
kind=
if [ "${SANITIZE:-0}" = 1 ]; then
    flags="$flags -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
    kind=sanitized-
    "$1" --emit-nominal-llvm-v1 "$source" -o "$work/guest.ll" --sanitize-address
else
    "$1" --emit-nominal-llvm-v1 "$source" -o "$work/guest.ll"
fi
# A program that waits or asks the host for something needs the program runtime. It ends
# with main's value as its exit status.
if grep -Eq '^declare .*@ores_source_root_' "$work/guest.ll"; then
    # shellcheck disable=SC2086 # the flags are meant to split
    "$cc" $flags -Wno-override-module -c -x ir "$work/guest.ll" -o "$work/guest.o"
    command -v "$cc++" > /dev/null && export CXX="${CXX:-$cc++}"
    CLANG=$cc bash "$include/../../../scripts/build-native-source-cli.sh" "$work/guest.o" "$work/linked" \
        > "$work/link.log" 2>&1 || { cat "$work/link.log" >&2; exit 1; }
    cp "$work/linked/native-cli" "$3"
    exit
fi
cat > "$work/host.c" <<'C'
#include <stdint.h>
#include <stdio.h>
extern int32_t oreslang_nominal_entry_v1(int64_t *);
int main(void) {
    int64_t value = 0;
    if (oreslang_nominal_entry_v1(&value) != 0) {
        fputs("guest failed\n", stderr);
        return 1;
    }
    printf("%lld\n", (long long)value);
    return 0;
}
C
objects=${ATTO_RUNTIME_OBJECTS:-$work}
mkdir -p "$objects"
output=$3
set --
for unit in RecordRegion IntArrayRegion StringRegion StringArrayCodec StringSplit RecordTextRetention ProcessValues; do
    object=$objects/$kind$unit.o
    if [ ! -f "$object" ]; then
        # Renamed into place, so runs that share the directory never read half a file.
        # shellcheck disable=SC2086 # the flags are meant to split
        "$cc" $flags -std=c11 -I "$include" -c "$include/oreslang/runtime/Native$unit.c" -o "$work/$unit.part"
        mv "$work/$unit.part" "$object"
    fi
    set -- "$@" "$object"
done
# shellcheck disable=SC2086
"$cc" $flags -Wno-override-module "$work/host.c" -x ir "$work/guest.ll" -x none "$@" -o "$output"
