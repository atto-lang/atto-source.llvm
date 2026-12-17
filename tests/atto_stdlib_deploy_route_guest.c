/*
 * Compiled-guest check of the SHARED stdlib module
 * atto-common-source stdlib/core/deploy_route.atto, built by this LLVM
 * backend. Its routing must equal the shared vectors and this backend's
 * native deployment runtime (atto_deploy_bucket_v1) bit for bit.
 * Usage: guest <bucket-vectors-v1.txt>
 */
#include "oreslang/runtime/AttoActorDeployV1.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int64_t deploy_bucket_v1(int64_t salt_hi, int64_t salt_lo, int64_t key_hi, int64_t key_lo);
int64_t deploy_routes_to_candidate(int64_t bucket, int64_t bps);
int64_t deploy_bps_valid(int64_t bps);
int64_t deploy_generation_next(int64_t generation);
int64_t deploy_epoch_accepts(int64_t expected, int64_t current);
int64_t deploy_code_abi_compatible(int64_t, int64_t, int64_t, int64_t, int64_t,
                                   int64_t, int64_t, int64_t, int64_t, int64_t);

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_STDLIB_DEPLOY_ROUTE_FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int64_t guest_bucket(uint64_t salt, uint64_t key) {
    return deploy_bucket_v1((int64_t)(salt >> 32), (int64_t)(salt & 0xffffffffu),
                            (int64_t)(key >> 32), (int64_t)(key & 0xffffffffu));
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    FILE* f = fopen(argv[1], "r");
    CHECK(f);
    char line[256];
    int vectors = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        unsigned long long salt, key; unsigned bucket;
        CHECK(sscanf(line, "%llx %llx %u", &salt, &key, &bucket) == 3);
        CHECK(guest_bucket(salt, key) == (int64_t)bucket);
        ++vectors;
    }
    fclose(f);
    CHECK(vectors >= 32);
    /* Guest == native runtime on 200000 more (salt, key) pairs. */
    const uint64_t salt = UINT64_C(0xA770DE9107);
    unsigned hit = 0;
    for (uint64_t k = 0; k < 100000; ++k) {
        const uint64_t key = k * UINT64_C(0x9E3779B97F4A7C15);
        CHECK(guest_bucket(salt, key) == (int64_t)atto_deploy_bucket_v1(salt, key));
        CHECK(guest_bucket(~salt, k) == (int64_t)atto_deploy_bucket_v1(~salt, k));
        hit += guest_bucket(salt, k) < 100;
    }
    CHECK(hit >= 900 && hit <= 1100);
    /* Fail-closed edges. */
    CHECK(deploy_bucket_v1(-1, 0, 0, 0) == -1 && deploy_bucket_v1(0, 0, INT64_C(4294967296), 0) == -1);
    CHECK(deploy_routes_to_candidate(99, 100) && !deploy_routes_to_candidate(100, 100));
    CHECK(!deploy_routes_to_candidate(-1, 100) && !deploy_routes_to_candidate(5, 10001));
    CHECK(deploy_bps_valid(0) && deploy_bps_valid(10000) && !deploy_bps_valid(10001) && !deploy_bps_valid(-1));
    CHECK(deploy_generation_next(1) == 2 && deploy_generation_next(0) == -1);
    CHECK(deploy_generation_next(INT64_MAX - 1) == -1);
    CHECK(deploy_epoch_accepts(3, 3) && !deploy_epoch_accepts(2, 3) && !deploy_epoch_accepts(0, 0));
    CHECK(deploy_code_abi_compatible(1, 7, 8, 9, 0, 1, 7, 8, 9, 0));
    CHECK(!deploy_code_abi_compatible(1, 7, 8, 9, 0, 2, 7, 8, 9, 0));
    CHECK(!deploy_code_abi_compatible(1, 7, 8, 9, 0, 1, 7, 8, 10, 0)); /* parent CONTROL contract differs */
    CHECK(!deploy_code_abi_compatible(1, 7, 8, 0, 0, 1, 7, 8, 0, 0));
    printf("ATTO_STDLIB_DEPLOY_ROUTE_GUEST_PASS vectors=%d native_equal=200000 one_percent=%u\n", vectors, hit);
    return 0;
}
