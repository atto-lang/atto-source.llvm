#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
cat > "$work/guest.c" <<'C'
#include "oreslang/runtime/NativeSourceHttpOperationsV1.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include "oreslang/runtime/NativeStringSplit.h"
#include <stdlib.h>
static void init(OresActorI64Heap* h, uint64_t d, uint64_t e) { (void)h; (void)d; (void)e; abort(); }
static int64_t receive(OresActorI64Heap* h, uint64_t d, uint64_t e, int64_t m) { (void)h; (void)d; (void)e; (void)m; abort(); }
uint64_t oreslang_source_http_actor_count(void) { return 1; }
int32_t oreslang_source_http_actor_descriptor(uint64_t i, uint64_t n, OresSourceHttpActorDescriptorV1* out) {
    if (i || n != sizeof(*out) || !out) return 0;
    *out = (OresSourceHttpActorDescriptorV1){1, sizeof(*out), "Probe", 5, init, receive, NULL, 0, 0, 0, 0, 0};
    return 1;
}
__attribute__((constructor)) static void outside_root(void) {
    if (ores_source_http_root_set_exit_code(99) != ORES_HTTP_DENIED) abort();
}
/* The builder must link the split runtime that compiled guests call. */
static void split_pieces(void) {
    OresNativeIntArrayRegion* arrays = oreslang_int_array_region_open();
    if (!arrays) abort();
    const uint64_t pieces = oreslang_int_array_new(arrays);
    if (ores_string_split_literal(arrays, pieces, ores_string_literal("a.b..c", 6),
                                  ores_string_literal(".", 1)) != ORES_NATIVE_ARRAY_OK) abort();
    if (oreslang_int_array_length(arrays, pieces) != 4) abort();
    oreslang_int_array_drop(arrays, pieces);
    oreslang_int_array_region_close(arrays);
}
int64_t oreslang_source_http_main_init(OresSourceHttpRootContextV1* ctx) {
    (void)ctx;
    split_pieces();
    if (ores_source_http_root_set_exit_code(298) != ORES_HTTP_OK) abort();
    if (ores_source_http_root_set_exit_code(3) != ORES_HTTP_DENIED) abort();
    return ORES_SOURCE_HTTP_ROOT_COMPLETED;
}
int64_t oreslang_source_http_main_resume(OresSourceHttpRootContextV1* ctx, int64_t pc) { (void)ctx; (void)pc; abort(); }
void oreslang_source_http_main_retire(OresSourceHttpRootContextV1* ctx) {
    (void)ctx;
    if (ores_source_http_root_set_exit_code(7) != ORES_HTTP_DENIED) abort();
}
C
"${CLANG:-clang}" -std=c11 -I "$root/src/main/cpp" -c "$work/guest.c" -o "$work/guest.o"
"$root/scripts/build-native-source-http.sh" "$work/guest.o" "$work/runtime" >/dev/null
for carriers in 1 4; do
  status=0
  "$work/runtime/native-http-server" 0 16 "$carriers" >"$work/out" 2>"$work/err" || status=$?
  [[ $status == 42 && ! -s "$work/out" && ! -s "$work/err" ]]
done
printf 'NATIVE_SOURCE_HTTP_ROOT_EXIT_PASS\n'
