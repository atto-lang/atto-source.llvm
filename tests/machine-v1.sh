#!/bin/sh
# Run with sh tests/machine-v1.sh /absolute/path/to/atto-common-source
set -eu
root=$(CDPATH='' cd "$(dirname "$0")/.." && pwd)
cd "$root"
common=$(CDPATH='' cd "${1:?common source checkout required}/shared/state_machine_v1" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
export CARGO_TARGET_DIR="$work/target"
export MACHINE_CHECKER="$work/checker"
g++ -std=c++20 -Wall -Wextra -Werror "$common/portable.cpp" -o "$MACHINE_CHECKER"
cargo build --offline --bin atto-llvm --bin attoc-llvm
cargo build --offline --manifest-path frontend/Cargo.toml --bin attoc
rustc --edition 2021 --test frontend/src/machine_v1.rs -o "$work/unit"
"$work/unit"
cat > "$work/dispatch" <<'DRIVER'
#!/bin/sh
set -eu
case "$1" in
  llvm) compiler=atto-llvm ;;
  wasm) compiler=attoc ;;
  *) exit 2 ;;
esac
exec "$CARGO_TARGET_DIR/debug/$compiler" --machine-v1 "$MACHINE_CHECKER"
DRIVER
chmod 700 "$work/dispatch"
"$CARGO_TARGET_DIR/debug/attoc-llvm" --machine-v1 "$MACHINE_CHECKER" < "$common/join.atto" > "$work/alias"
"$work/dispatch" llvm < "$common/join.atto" > "$work/primary"
cmp "$work/alias" "$work/primary"
python3 -O "$common/portable_test.py" "$work/dispatch"
