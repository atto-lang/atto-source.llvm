#!/usr/bin/env bash
# Native host ABI and independent fail-closed mutations; not compiler-backed guest proof.
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
workspace="$(mktemp -d)"
trap 'rm -rf "$workspace"' EXIT
ulimit -c 0
compiler="${CC:-cc}"
source="$root/src/main/cpp/oreslang/runtime/NativeRecordRegion.c"
test_source="$root/tests/native_record_region_test.c"
includes=("-I$root/src/main/cpp" "-I$root/src/main/cpp/oreslang/runtime")
flags=(-std=c11 -O1 -g -Wall -Wextra -Werror -pthread -DORESLANG_RECORD_TEST_ALLOC_FAILURE=1)
"$compiler" "${flags[@]}" "${includes[@]}" "$test_source" "$source" -o "$workspace/baseline"
"$workspace/baseline"

# Exactly one match per source mutation, otherwise fail before running tests.
replace_exact_once() {
    local original="$1" replacement="$2" output="$3"
    awk -v needle="$original" -v new="$replacement" '
        {
            at = index($0, needle)
            if (at) {
                replacements++
                $0 = substr($0, 1, at - 1) new substr($0, at + length(needle))
            }
            print
        }
        END { if (replacements != 1) exit 9 }
    ' "$source" > "$output"
}
check_killed_mutant() {
    local label="$1" file="$2" output="$workspace/$1"
    "$compiler" "${flags[@]}" "${includes[@]}" "$test_source" "$file" -o "$output"
    local status=0
    "$output" > "$workspace/${label}.log" 2>&1 || status=$?
    if (( status == 0 )); then
        echo "FAIL: mutation $label survived" >&2
        return 1
    fi
    if ! grep -q '^record region: line ' "$workspace/${label}.log"; then
        echo "FAIL: $label exited without a test assertion; not mutation evidence" >&2
        cat "$workspace/${label}.log" >&2
        return 1
    fi
    printf 'PASS: mutation %s killed by native assertion (exit %s)\n' "$label" "$status"
}
replace_exact_once '            !(header.writable_fields & (UINT32_C(1) << (unsigned)field))' '            0' "$workspace/no-write-mask.c"
check_killed_mutant writable-mask "$workspace/no-write-mask.c"
replace_exact_once '            (uint64_t)field >= header.count || !(header.writable_fields & (UINT32_C(1) << (unsigned)field))' '            (uint64_t)field >= header.count' "$workspace/no-scalar-write-mask.c"
check_killed_mutant scalar-writable-mask "$workspace/no-scalar-write-mask.c"
replace_exact_once 'generation != r->generation' '0' "$workspace/no-generation-fence.c"
check_killed_mutant generation-fence "$workspace/no-generation-fence.c"

replace_exact_once 'owner != current ||' '0 ||' "$workspace/no-scratch-write-fence.c"
check_killed_mutant scratch-write-fence "$workspace/no-scratch-write-fence.c"

replace_exact_once '            if (kept[i] == ores_region_handle(r->generation, attached->slot)) return 0;' '            (void)i;' "$workspace/no-round-owner-fence.c"
check_killed_mutant round-owner-fence "$workspace/no-round-owner-fence.c"
replace_exact_once 'if (kept[i] == next) kept[i] = moved;' '(void)moved;' "$workspace/no-round-new-handle.c"
check_killed_mutant round-new-handle "$workspace/no-round-new-handle.c"

# The short path for records of the running region makes the same checks itself.
replace_exact_once 'ores_region_handle_generation(handle) != r->generation' '0' "$workspace/no-own-generation.c"
check_killed_mutant own-generation "$workspace/no-own-generation.c"
replace_exact_once 'schema > 0 && found == schema ? record' 'schema > 0 ? record' "$workspace/no-own-schema.c"
check_killed_mutant own-schema "$workspace/no-own-schema.c"
replace_exact_once '(header_word(own, offsetof(RecordHeader, writable_fields)) & (UINT32_C(1) << (unsigned)field))' '1' "$workspace/no-own-write-mask.c"
check_killed_mutant own-writable-mask "$workspace/no-own-write-mask.c"
replace_exact_once 'if (own && field >= 0 && (uint64_t)field < header_word(own, offsetof(RecordHeader, count))) {' 'if (own && field >= 0) {' "$workspace/no-own-read-bound.c"
check_killed_mutant own-read-bound "$workspace/no-own-read-bound.c"

# The call that checks and reads in one step.
replace_exact_once '(fields < 0 || (uint64_t)fields == count)' '1' "$workspace/no-read-shape.c"
check_killed_mutant read-shape "$workspace/no-read-shape.c"
replace_exact_once 'if (field >= 0 && (uint64_t)field < count && (fields' 'if ((fields' "$workspace/no-read-bound.c"
check_killed_mutant read-bound "$workspace/no-read-bound.c"
replace_exact_once 'read.status = current_region()->failed != 0;' 'read.status = 0;' "$workspace/no-read-failure.c"
check_killed_mutant read-failure "$workspace/no-read-failure.c"
