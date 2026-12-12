#pragma once
/* Pure admission predicates for the trusted source actor bootstrap.
 * Callers must obtain flags from authenticated runtime state after callback
 * return; these predicates do not themselves establish physical quiescence. */
static inline int ores_source_sync_commit_allowed(int faulted, int logical_active,
        int scratch_active, int vm_active, int vm_ok) {
    return !faulted && !logical_active && !scratch_active && !vm_active && vm_ok;
}
static inline int ores_source_reclaim_allowed(int physical_done, int retained,
        int scratch_active, int vm_active) {
    return physical_done && !retained && !scratch_active && !vm_active;
}
