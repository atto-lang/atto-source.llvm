#!/usr/bin/env bash
# Linux ELF link-interposition witness; not a process-wide allocation monitor.
set -euo pipefail
compiler=$1
clang=$2
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cat > "$work/deny.c" <<'C'
#define _GNU_SOURCE
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/types.h>
void *__wrap_malloc(size_t n) { (void)n; _Exit(97); }
void *__wrap_calloc(size_t n, size_t s) { (void)n; (void)s; _Exit(97); }
void *__wrap_realloc(void *p, size_t n) { (void)p; (void)n; _Exit(97); }
void *__wrap_aligned_alloc(size_t a, size_t n) { (void)a; (void)n; _Exit(97); }
int __wrap_posix_memalign(void **p, size_t a, size_t n) { (void)p; (void)a; (void)n; _Exit(97); }
void *__wrap_mmap(void *p, size_t n, int prot, int flags, int fd, off_t off) {
  (void)p; (void)n; (void)prot; (void)flags; (void)fd; (void)off; _Exit(97);
}
C
cat > "$work/control.c" <<'C'
#define _GNU_SOURCE
#include <stdlib.h>
#include <sys/mman.h>
int main(int argc, char **argv) {
  if (argc != 2) return 98;
  void *p = NULL;
  switch (argv[1][0]) {
    case 'm': p = malloc(32); break;
    case 'c': p = calloc(2,16); break;
    case 'r': p = realloc(NULL,32); break;
    case 'a': p = aligned_alloc(16,32); break;
    case 'p': if (posix_memalign(&p,16,32)) return 98; break;
    case 'v': p = mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0); break;
    default: return 98;
  }
  return p == NULL ? 98 : 99;
}
C
wrap=()
for sym in malloc calloc realloc aligned_alloc posix_memalign mmap; do wrap+=("-Wl,--wrap=$sym"); done
"$clang" -std=c11 -O2 -Wall -Wextra -Werror -fno-builtin -c "$work/deny.c" -o "$work/deny.o"
"$clang" -std=c11 -O0 -Wall -Wextra -Werror -fno-builtin "$work/control.c" "$work/deny.o" "${wrap[@]}" -o "$work/control"
for control in m c r a p v; do
  set +e
  "$work/control" "$control"
  rc=$?
  set -e
  test "$rc" = 97
done
echo 'DEFER_ALLOCATOR_DENIAL_CONTROLS_PASS count=6'
names=(native-defer-field-return.ores native-defer-lifo-cfg.ores native-defer-multiguard-cfg.ores native-defer-nested-allocator-denial.ores)
expected=(222 111 15 132)
for i in "${!names[@]}"; do
  fixture="$root/tests/fixtures/${names[$i]}"
  "$compiler" "$fixture" > "$work/guest.ll"
  test -s "$work/guest.ll"
  for opt in 0 2; do
    "$clang" "-O$opt" -x ir -c "$work/guest.ll" -o "$work/guest.o"
    nm -u "$work/guest.o"
    "$clang" "$work/guest.o" "$work/deny.o" "${wrap[@]}" -o "$work/guest"
    set +e
    timeout 30s "$work/guest" > "$work/stdout" 2> "$work/stderr"
    rc=$?
    set -e
    printf 'fixture=%s O%s exit=%s expected=%s\n' "${names[$i]}" "$opt" "$rc" "${expected[$i]}"
    test "$rc" = "${expected[$i]}"
    test ! -s "$work/stdout"
    test ! -s "$work/stderr"
    sha256sum "$work/guest.ll" "$work/guest"
  done
done
echo 'DEFER_ALLOCATOR_DENIAL_PASS guests=8 controls=6'
