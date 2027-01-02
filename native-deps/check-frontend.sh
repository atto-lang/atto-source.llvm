#!/bin/sh
# Test the shared frontend without linking any runtime.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
build() {
    "${CXX:-c++}" -std=c++17 -Wall -Wextra -Werror -Isrc/main/cpp native-deps/session-check.cpp "$@"
}
build -o "$tmp/driver"
build -DATTO_TENANT_ONLY -o "$tmp/tenant"
driver=$tmp/driver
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
set -- --native-session-v1 regular archive_store session_blocking "$hash" "$src"
reject "$tmp/tenant" "$@"
reject "$driver" --native-session-v1 tenant archive_store session_blocking "$hash" "$src"
reject "$driver" --native-session-v1 regular archive_store session_blocking bad "$src"
reject "$driver" "$@" extra
"$driver" "$@" > "$tmp/actual"
printf 'p00a00s01r02\n' > "$tmp/expected"
cmp "$tmp/actual" "$tmp/expected"
# Link from C, including a deliberately short destination.
cat > "$tmp/client.c" <<'C'
#include <string.h>
extern int atto_check_session_v1(int, const char *const *, char *, size_t);
int main(int argc, char **argv) {
    if (argc != 7) return 1;
    const char *args[7];
    for (int i = 0; i < 7; ++i) args[i] = argv[i];
    char plan[197];
    memset(plan, '!', sizeof plan);
    if (!atto_check_session_v1(argc, args, plan, 195) || plan[0] != '!') return 1;
    if (!atto_check_session_v1(argc, args, NULL, 196)) return 1;
    if (atto_check_session_v1(argc, args, plan, 196)) return 1;
    return plan[196] != '!' || strcmp(plan, "p00a00s01r02") != 0;
}
C
"${CC:-cc}" -std=c11 -Werror -Wall -Wextra -c "$tmp/client.c" -o "$tmp/client.o"
build -DATTO_SESSION_LIBRARY "$tmp/client.o" -o "$tmp/client"
"$tmp/client" "$@"
mv "$src" "$tmp/moved"
ln -s "$tmp/moved" "$src"
reject "$driver" "$@"
rm "$src"
sed 's/defer stmt.close()/stmt.close()/' "$tmp/moved" > "$src"
reject "$driver" "$@"
