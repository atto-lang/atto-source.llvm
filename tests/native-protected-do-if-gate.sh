#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
clang="$2"
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$root"
fixture=contracts/v1/semantics/fixtures/native-try-finally-return-snapshot.ores
node --input-type=module - "$fixture" "$work" <<'JS'
import assert from 'node:assert/strict';
import {readFileSync,writeFileSync} from 'node:fs';
import {join} from 'node:path';
const [fixture,work]=process.argv.slice(2);
const original=readFileSync(fixture,'utf8');
const anchor='if (path eq 0) { return c.value; } fi';
assert.equal(original.split(anchor).length,2,'protected guard fixture drift');
const variants={
  legacy:anchor,
  canonical:'do if (path eq 0) then return c.value; fi',
  nonreturn:'do if (path eq 0) then c.value = 7; fi',
  dispatch:'do match path over _ -> 1; end',
  suspension:'await c.get_done();',
  effectful:'do if (effectful()) then return c.value; fi',
};
for(const [name,replacement] of Object.entries(variants)){
  let source=original.replace(anchor,replacement);
  if(name==='effectful')source='fnc effectful(): bool { return true; }\n'+source;
  writeFileSync(join(work,name+'.ores'),source);
}
JS
for name in legacy canonical; do
  timeout 60s "$compiler" "$work/$name.ores" > "$work/$name.ll" 2> "$work/$name.err"
  test ! -s "$work/$name.err"
  test -s "$work/$name.ll"
  for opt in 0 2; do
    "$clang" "-O$opt" -x ir "$work/$name.ll" -o "$work/guest"
    rc=0
    timeout 30s "$work/guest" > "$work/out" 2> "$work/err" || rc=$?
    test "$rc" = 42
    test ! -s "$work/out"
    test ! -s "$work/err"
    echo "PROTECTED_DO_IF_GUEST_PASS $name O$opt"
  done
done
for name in nonreturn dispatch suspension effectful; do
  rc=0
  timeout 60s "$compiler" "$work/$name.ores" > "$work/rejected.ll" 2> "$work/rejected.err" || rc=$?
  test "$rc" = 1
  test ! -s "$work/rejected.ll"
  case "$name" in
    nonreturn) grep -F 'native terminal try supports only guarded return branches' "$work/rejected.err";;
    effectful) grep -F 'native protected try guard requires a pure nonthrowing bool expression' "$work/rejected.err";;
    dispatch|suspension) grep -E 'native (terminal try supports only return guards|async/channel/select boundary unsupported)' "$work/rejected.err";;
  esac
  echo "PROTECTED_DO_IF_REJECTION_PASS $name"
done
