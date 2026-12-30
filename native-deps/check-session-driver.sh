#!/bin/sh
# Only the generated ABI call is tested here. The launcher is a C test double.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
build() {
    "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -Isrc/main/cpp native-deps/driver-test.cpp "$@"
}
build -o "$tmp/driver"
build -DATTO_TENANT_ONLY -o "$tmp/tenant"
driver=${ATTO_LLVM_DRIVER:-$tmp/driver}
hash=$(printf '%064d' 0)
src=$tmp/input.atto
cat > "$src" <<'ATTO'
import store from "native:archive_store";
pub fnc main(Bytes payload): int {
  const db = store.open_blocking();
  defer db.close();
  const stmt = db.prepare_verify_blocking();
  defer stmt.close();
  const int row = db.append_blocking(payload);
  return stmt.verify_blocking(row, payload);
}
ATTO
reject() {
    status=0
    "$@" > "$tmp/rejected" 2>/dev/null || status=$?
    test "$status" = 1
    test ! -s "$tmp/rejected"
}
emit() { "$driver" --native-session-v1 regular archive_store session_blocking "$hash" "$src" "$@"; }
reject "$tmp/tenant" --native-session-v1 regular archive_store session_blocking "$hash" "$src"
reject "$driver" --native-session-v1 tenant archive_store session_blocking "$hash" "$src"
reject "$driver" --native-session-v1 regular other session_blocking "$hash" "$src"
reject "$driver" --native-session-v1 regular archive_store other "$hash" "$src"
reject "$driver" --native-session-v1 regular archive_store session_blocking bad "$src"
reject "$driver" --native-dep-v1 regular archive_store session_blocking "$hash" "$src"
reject emit extra
emit > "$tmp/main.ll"
"${LLC:-llc}" -filetype=obj -relocation-model=pic -o "$tmp/main.o" "$tmp/main.ll"
cat > "$tmp/verify.c" <<'C'
#include <string.h>
int atto_native_launch_session(int argc, char **argv, const char *pkg, const char *symbol,
                               const char *digest, const char *plan) {
    return !(argc == 2 && !strcmp(argv[1],"probe") && !strcmp(pkg,"archive_store") &&
             !strcmp(symbol,"session_blocking") && strlen(digest)==64 &&
             strspn(digest,"0")==64 && !strcmp(plan,"p00a00s01r02"));
}
C
"${CC:-cc}" -std=c17 -Wall -Wextra -Werror "$tmp/main.o" "$tmp/verify.c" -o "$tmp/check"
"$tmp/check" probe
cp "$src" "$tmp/good"
for edit in 's/defer stmt.close();/stmt.close();/' 's/defer stmt.close();/db.close();/' \
    's/verify_blocking(row,/verify_blocking(unknown,/' 's/native:archive_store/native:other/'; do
    sed "$edit" "$tmp/good" > "$src"
    reject emit
done
echo 'import db from "native:archive_store"; pub fnc main(Bytes p): int { return db.session_blocking(p); }' > "$src"
reject emit
"$driver" --native-dep-v1 regular archive_store session_blocking "$hash" "$src" > "$tmp/raw"
grep -q atto_native_launch_bytes "$tmp/raw"
echo 'import db from "native:archive_store"; pub fnc main(): int { return db.sum(1, 2); }' > "$src"
reject emit
"$driver" --native-dep-v1 regular archive_store sum "$hash" "$src" > "$tmp/scalar"
grep -q atto_native_launch "$tmp/scalar"
