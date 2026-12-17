#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Trusted scheduler lock required for every operation. One entry per lifetime
 * admission, not per live slot. A scheduler-owned one-based token indexes it.
 * Terminal accounting is not compiler semantic coverage or guest cleanup proof. */
typedef struct {
    uint64_t slot, generation;
    unsigned terminal;
} OresCoverageEntryV1;
typedef struct {
    uint64_t domain, admitted, accepted, processed, abandoned;
    uint8_t map[32], session[32];
} OresCoverageLifecycleReportV1;
typedef enum {
    ORES_COVERAGE_PENDING_V1 = 0,
    ORES_COVERAGE_COMPLETE_V1 = 1,
    ORES_COVERAGE_SATURATED_V1 = 2
} OresCoverageLifecycleStatusV1;
typedef struct {
    OresCoverageEntryV1* entries;
    size_t capacity, used, receipted;
    unsigned frozen, failed, published;
    OresCoverageLifecycleReportV1 report;
} OresCoverageLifecycleV1;

static inline int ores_coverage_init_v1(OresCoverageLifecycleV1* c,
        OresCoverageEntryV1* storage, size_t capacity, uint64_t domain,
        const uint8_t map[32], const uint8_t session[32]) {
    if (!c || c->entries || !storage || !capacity || capacity > UINT32_MAX ||
        !domain || !map || !session) return 0;
    memset(c,0,sizeof(*c));
    c->entries=storage; c->capacity=capacity; c->report.domain=domain;
    memcpy(c->report.map,map,32); memcpy(c->report.session,session,32);
    return 1;
}
static inline int ores_coverage_admit_v1(OresCoverageLifecycleV1* c,
        uint64_t slot, uint64_t generation, uint32_t* token) {
    /* Caller proves slot is unspawned and generation is fresh. */
    if (!c->entries || c->frozen || c->failed || c->used == c->capacity ||
        !generation || !token || *token) return 0;
    const OresCoverageEntryV1 entry={slot,generation,0};
    c->entries[c->used]=entry;
    ++c->used; *token=(uint32_t)c->used;
    c->report.admitted=(uint64_t)c->used;
    return 1;
}
static inline uint64_t ores_coverage_add_v1(uint64_t a,uint64_t b) {
    return b > UINT64_MAX-a ? UINT64_MAX : a+b;
}
static inline int ores_coverage_receipt_v1(OresCoverageLifecycleV1* c,
        uint32_t token, uint64_t domain, uint64_t slot, uint64_t generation,
        uint64_t accepted, uint64_t processed, uint64_t abandoned) {
    if (!c->entries) return 0;
    if (!token || token > c->used || domain != c->report.domain ||
        c->entries[token-1].slot != slot || c->entries[token-1].generation != generation ||
        c->entries[token-1].terminal || processed > accepted || abandoned != accepted-processed) {
        c->failed=1; return 0;
    }
    c->report.accepted=ores_coverage_add_v1(c->report.accepted,accepted);
    c->report.processed=ores_coverage_add_v1(c->report.processed,processed);
    c->report.abandoned=ores_coverage_add_v1(c->report.abandoned,abandoned);
    c->entries[token-1].terminal=1; ++c->receipted;
    return 1;
}
static inline OresCoverageLifecycleStatusV1 ores_coverage_snapshot_v1(
        const OresCoverageLifecycleV1* c, OresCoverageLifecycleReportV1* out) {
    if (!out || !c->entries || !c->frozen || c->failed || !c->used || c->receipted != c->used)
        return ORES_COVERAGE_PENDING_V1;
    *out=c->report;
    return c->report.accepted == UINT64_MAX || c->report.processed == UINT64_MAX ||
           c->report.abandoned == UINT64_MAX ? ORES_COVERAGE_SATURATED_V1 : ORES_COVERAGE_COMPLETE_V1;
}
static inline OresCoverageLifecycleStatusV1 ores_coverage_publish_v1(
        OresCoverageLifecycleV1* c, OresCoverageLifecycleReportV1* out) {
    if (c->published) return ORES_COVERAGE_PENDING_V1;
    OresCoverageLifecycleStatusV1 status=ores_coverage_snapshot_v1(c,out);
    if (status != ORES_COVERAGE_PENDING_V1) c->published=1;
    return status;
}
