#!/usr/bin/env bash
set -euo pipefail
compiler="$1"
work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
ulimit -c 0
run_guest() {
  local name="$1" expected="$2" opt status
  "$compiler" "$work/$name.atto" -o "$work/$name.ll" --emit-llvm
  for opt in 0 2; do
    clang -O"$opt" "$work/$name.ll" -o "$work/guest"
    if test "$expected" = 132; then
      # LLVM trap on the Linux x86_64 test target is SIGILL. Observe the
      # direct child, not timeout's signal propagation or diagnostic stream.
      node - "$work/guest" <<'NODE'
const { spawnSync } = require("node:child_process");
const p = spawnSync(process.argv[2], [], { timeout: 10000 });
if (p.error || p.status !== null || p.signal !== "SIGILL" ||
    p.stdout.length !== 0 || p.stderr.length !== 0) {
  console.error("unexpected overflow receipt", p);
  process.exit(1);
}
NODE
      status=132
    else
      status=0
      timeout 10s "$work/guest" >"$work/stdout" 2>"$work/stderr" || status=$?
      test "$status" = "$expected"
      test ! -s "$work/stdout"
      test ! -s "$work/stderr"
    fi
    echo "NATIVE_LOOP_GUEST_PASS name=$name opt=$opt status=$status"
  done
}
cat > "$work/while.atto" <<'ATTO'
fnc count(int mut n): int {
    let int sum = 0;
    while n > 0 do
        set sum <- sum + n;
        set n <- n - 1;
    done
    return sum;
}
pub fnc main(): int {
    if count(0) neq 0 then return 1; fi
    if count(8) neq 36 then return 2; fi
    return count(8) + 6;
}
ATTO
run_guest while 42
cat > "$work/for-continue.atto" <<'ATTO'
pub fnc main(): int {
    let int sum = 0;
    for (let int i = 0; i < 10; set i <- i + 1) {
        if i < 4 then continue; fi
        if i eq 8 then break; fi
        set sum <- sum + i;
    }
    return sum + 20;
}
ATTO
run_guest for-continue 42
cat > "$work/nested.atto" <<'ATTO'
pub fnc main(): int {
    let int sum = 0;
    let int i = 0;
    while i < 5 do
        set i <- i + 1;
        if i eq 2 then continue; fi
        let int j = 0;
        loop {
            set j <- j + 1;
            if j eq 2 then continue; fi
            if j eq 4 then break; fi
            set sum <- sum + i;
        }
        if i eq 4 then break; fi
    done
    return sum + 26;
}
ATTO
run_guest nested 42
cat > "$work/early-return.atto" <<'ATTO'
fnc pick(bool early): int {
    let int n = 0;
    loop {
        if early then return 42; else set n <- n + 1; fi
        if n eq 2 then break; fi
    }
    return 40 + n;
}
pub fnc main(): int {
    if pick(true) neq 42 then return 1; fi
    return pick(false);
}
ATTO
run_guest early-return 42
cat > "$work/condition-call.atto" <<'ATTO'
fnc less(int n): bool { return n < 6; }
pub fnc main(): int {
    let int i = 0;
    while less(i) && i < 7 do
        set i <- i + 1;
    done
    return i + 36;
}
ATTO
run_guest condition-call 42
cat > "$work/overflow.atto" <<'ATTO'
pub fnc main(): int {
    let int n = 9223372036854775807;
    while n > 0 do set n <- n + 1; done
    return 42;
}
ATTO
run_guest overflow 132
for name in break continue immutable nonbool; do
  case "$name" in
    break) source='pub fnc main(): int { break; return 42; }';;
    continue) source='pub fnc main(): int { continue; return 42; }';;
    immutable) source='pub fnc main(): int { const n = 0; while n < 1 do set n <- n + 1; done return 42; }';;
    nonbool) source='pub fnc main(): int { while 1 do break; done return 42; }';;
  esac
  printf '%s\n' "$source" > "$work/bad.atto"
  rm -f "$work/bad.ll"
  if "$compiler" "$work/bad.atto" -o "$work/bad.ll" --emit-llvm; then
    echo "Unexpected loop admission: $name" >&2; exit 1
  fi
  test ! -e "$work/bad.ll"
done
echo 'NATIVE_LOOP_CFG_PASS executions=12 rejections=4'
