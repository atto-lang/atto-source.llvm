#!/usr/bin/env bash
# Actual native and Wasm guest qualification, not a host model.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."
rustc --version
cargo build --locked --bin atto-llvm
cargo test --locked --manifest-path frontend/Cargo.toml --lib contextual_specialization::tests -- --nocapture
cargo test --locked --manifest-path frontend/Cargo.toml --lib contextual_specialization::tests::guest_capture -- --ignored --exact contextual_specialization::tests::guest_capture
cargo test --locked --bin atto-llvm incremental_objects::tests -- --nocapture
cargo test --locked --bin atto-llvm incremental_objects::persistent::tests -- --nocapture
python3 - <<'PY'
import pathlib, subprocess, tempfile
cli=pathlib.Path('target/debug/atto-llvm').resolve()
with tempfile.TemporaryDirectory() as d:
    root=pathlib.Path(d)
    n=0
    for ty, values, replacement, expected in [('int','3,1,2','0','0\n1\n2\n'),('bool','true,false,true','false','false\nfalse\ntrue\n')]:
        for op in ['sort','sort_desc']:
            src=root/f'{ty}-{op}.atto'
            exe=root/f'{ty}-{op}'
            out=expected if op=='sort' else '\n'.join(reversed(expected.strip().split('\n')))+'\n'
            src.write_text(f'fnc choose(): int {{ return 0; }} pub fnc main(): void {{ val Array<{ty}> slots = [{values}]; val int index = choose(); slots[index] = {replacement}; slots.{op}(); stdio.println(slots[0]); stdio.println(slots[1]); stdio.println(slots[2]); return; }}')
            subprocess.run([str(cli),str(src),'-o',str(exe)],check=True,timeout=60)
            got=subprocess.run([str(exe)],capture_output=True,text=True,timeout=10,check=True)
            assert got.stdout==out,(ty,op,got.stdout,out)
            n+=1
    print(f'WIDTH_CORRECT_NATIVE_SEQUENCE_PASS guests={n}')
PY
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cat > "$work/positive.atto" <<'EOF'
// atto-ownership: borrow-default-v1
define class Parcel as pub let int padding = 99; pub let int value = 21; end
fnc get(Parcel p): int { return p.value; }
fnc forward(Parcel p): int { return get(p); }
pub fnc main(): int { let p = new Parcel(); return forward(p) + get(p); }
EOF
target/debug/atto-llvm "$work/positive.atto" -o "$work/positive.ll" --emit-llvm
grep -F 'define internal i64 @atto_ro_f0(ptr %arg0)' "$work/positive.ll"
grep -F 'getelementptr i8, ptr %arg0, i64 8' "$work/positive.ll"
test "$(grep -c 'alloca ' "$work/positive.ll")" = 1
if grep -E 'alloca ptr|store ptr|load ptr|noalias' "$work/positive.ll"; then exit 1; fi
for opt in 0 2; do
  clang -x ir -O"$opt" "$work/positive.ll" -o "$work/guest"
  status=0
  timeout 10s "$work/guest" || status=$?
  test "$status" = 42
  echo "native O$opt exit=$status"
done
sed 's/int value = 21/int value = 9223372036854775807/' "$work/positive.atto" > "$work/overflow.atto"
target/debug/atto-llvm "$work/overflow.atto" -o "$work/overflow.ll" --emit-llvm
clang -x ir -O2 "$work/overflow.ll" -o "$work/overflow"
status=0
(ulimit -c 0; "$work/overflow") || status=$?
test "$status" = 132
sed 's/return get(p);/return forward(p);/' "$work/positive.atto" > "$work/cycle.atto"
if target/debug/atto-llvm "$work/cycle.atto" -o "$work/cycle.ll" --emit-llvm; then exit 1; fi
test ! -e "$work/cycle.ll"
sha256sum "$work/"*.ll
ATTO_LLVM_COMPILER="$PWD/target/debug/atto-llvm" bash ci/test_closed_match_const_native.sh
cargo test --locked --bin atto-llvm native_readonly_tests -- --nocapture
cargo test --locked --bin atto-llvm native_mixed_scalar_ssa_tests -- --nocapture
# Restricted readonly code must not regain heap-backed generated copiers.
for op in 'copy!' 'copy!!'; do
  sed "s/return forward(p) + get(p);/let q = $op p; return get(q);/" "$work/positive.atto" > "$work/copy.atto"
  if target/debug/atto-llvm "$work/copy.atto" -o "$work/copy.ll" --emit-llvm > "$work/copy.log" 2>&1; then
    echo "unexpected readonly copy admission: $op" >&2
    exit 1
  fi
  grep -E 'E_COPY_OVERRIDE|E_COPY_UNPROVEN' "$work/copy.log"
  test ! -e "$work/copy.ll"
done
cargo test --locked --manifest-path frontend/Cargo.toml --lib -- --nocapture
echo LLVM_NATIVE_RECOVERY_GATE_PASS
