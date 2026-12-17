#!/usr/bin/env bash
# Exact generated native guests; regular files are intentionally not NIO sinks.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
compiler=${1:?compiler}
clang=${2:?matching clang}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
rt=src/main/cpp/oreslang/runtime
passed=0
for profile in O0 O2 sanitize; do
  flags=("-$profile")
  if test "$profile" = sanitize; then
    flags=(-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-pie -no-pie)
  fi
  for form in quoted pipe; do
    for kind in equal unequal output; do
      literal='"hello | café"'
      if test "$form" = pipe; then literal='@@EOF|hello | caféEOF|'; fi
      rhs='"hello | café"'
      want=42
      if test "$kind" = unequal; then rhs='"hello | cafe"'; want=17; fi
      {
        echo 'pub routine main(): int {'
        printf '  val string x = %s;\n' "$literal"
        if test "$kind" = output; then echo '  stdio.print(x);'; fi
        printf '  return x == %s ? 42 : 17;\n}\n' "$rhs"
      } > "$work/template.ores"
      "$compiler" "$work/template.ores" > "$work/template.ll"
      test -s "$work/template.ll"
      "$clang" "${flags[@]}" -x ir "$work/template.ll" -x c -std=c11 -I src/main/cpp "$rt/NativeStringRegion.c" "$rt/NativeIntArrayRegion.c" "$rt/NativeStringSplit.c" "$rt/NativeRecordRegion.c" -pthread -o "$work/template"
      # The runtime admits FIFO/socket/TTY only. Do not change the runtime to
      # satisfy a harness that incorrectly redirects directly to a file.
      set +e
      ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 "$work/template" 2>"$work/stderr" | cat > "$work/output"
      statuses=("${PIPESTATUS[@]}")
      set -e
      printf 'CASE profile=%s form=%s kind=%s exit=%s expected=%s\n' "$profile" "$form" "$kind" "${statuses[0]}" "$want"
      if test "${statuses[0]}" != "$want" || test "${statuses[1]}" != 0 || test -s "$work/stderr"; then
        od -An -tx1 "$work/output"; cat "$work/stderr" "$work/template.ll"; exit 1
      fi
      : > "$work/expected"
      if test "$kind" = output; then printf '%s' 'hello | café' > "$work/expected"; fi
      cmp "$work/expected" "$work/output"
      passed=$((passed+1))
      if test "$kind" = output; then
        # The same executable must fail closed on a regular file, with zero
        # guest output. This deliberately retains the rejected sink witness.
        set +e
        "$work/template" > "$work/denied" 2>"$work/denied.stderr"
        rc=$?
        set -e
        test "$rc" = 1
        test ! -s "$work/denied"
        test ! -s "$work/denied.stderr"
        passed=$((passed+1))
      fi
    done
  done
done
for literal in '@@EOF|missing close|' '@|${x}|' '@@bad tag|x|'; do
  printf 'pub routine main(): int { val string x = %s; return 42; }\n' "$literal" > "$work/rejected.ores"
  set +e
  "$compiler" "$work/rejected.ores" > "$work/rejected.ll" 2>"$work/rejected.err"
  rc=$?
  set -e
  test "$rc" != 0
  test ! -s "$work/rejected.ll"
  test -s "$work/rejected.err"
  passed=$((passed+1))
done
test "$passed" = 27
echo "PIPE_TEMPLATE_NATIVE_GUEST_PASS cases=$passed"
