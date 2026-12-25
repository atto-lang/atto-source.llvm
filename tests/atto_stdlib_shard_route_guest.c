/*
 * Compiled-guest check of the SHARED stdlib module
 * atto-common-source stdlib/core/shard_route.atto, built by this LLVM
 * backend. Its shard index must equal the shared conformance vectors and an
 * independent native reference (byte-wise unsigned big-endian digest mod
 * count) bit for bit.
 * Usage: guest <vectors.tsv>   (lines: "<count> <sha256-hex> <index>")
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int64_t shard_index_v1(int64_t count, int64_t w0, int64_t w1, int64_t w2, int64_t w3,
                       int64_t w4, int64_t w5, int64_t w6, int64_t w7);
int64_t shard_index_fold_word_v1(int64_t r, int64_t w, int64_t count);
int64_t shard_count_valid(int64_t count);
int64_t shard_placement_accepts(int64_t owner_epoch, int64_t table_epoch);

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_STDLIB_SHARD_ROUTE_FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int64_t guest(int64_t count, const uint32_t w[8]) {
    return shard_index_v1(count, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
}

/* Independent reference: the conformance definition, one octet at a time. */
static int64_t native_ref(int64_t count, const uint32_t w[8]) {
    uint64_t r = 0;
    for (int k = 0; k < 8; ++k)
        for (int s = 24; s >= 0; s -= 8) r = (r * 256u + ((w[k] >> s) & 0xffu)) % (uint64_t)count;
    return (int64_t)r;
}

static int parse_hex(const char* hex, uint32_t w[8]) {
    if (strlen(hex) != 64) return 0;
    for (int k = 0; k < 8; ++k) {
        char part[9];
        memcpy(part, hex + 8 * k, 8);
        part[8] = 0;
        unsigned v;
        if (sscanf(part, "%8x", &v) != 1) return 0;
        w[k] = v;
    }
    return 1;
}

static uint64_t rng = UINT64_C(0x5eed5eed);
static uint32_t next32(void) {
    rng = rng * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
    return (uint32_t)(rng >> 32);
}

int main(int argc, char** argv) {
    CHECK(argc == 2);
    FILE* f = fopen(argv[1], "r");
    CHECK(f);
    char line[256];
    int vectors = 0;
    while (fgets(line, sizeof line, f)) {
        long long count, index;
        char hex[80];
        uint32_t w[8];
        CHECK(sscanf(line, "%lld %79s %lld", &count, hex, &index) == 3);
        CHECK(parse_hex(hex, w));
        CHECK(guest(count, w) == index);
        CHECK(native_ref(count, w) == index);
        /* streaming fold composes to the full index */
        int64_t r = 0;
        for (int k = 0; k < 8; ++k) r = shard_index_fold_word_v1(r, w[k], count);
        CHECK(r == index);
        ++vectors;
    }
    fclose(f);
    CHECK(vectors == 156);

    /* Guest == native reference on 200000 random digests and counts. */
    static const int64_t fixed[] = {1, 2, 3, 255, 256, 65536, 999983, 1073741824, 2147483646, 2147483647};
    for (int i = 0; i < 200000; ++i) {
        uint32_t w[8];
        for (int k = 0; k < 8; ++k) w[k] = next32();
        const int64_t count = (i % 2) ? fixed[(i / 2) % 10] : (int64_t)(next32() % 2147483647u) + 1;
        CHECK(guest(count, w) == native_ref(count, w));
    }

    /* Fail-closed edges. */
    const uint32_t z[8] = {0};
    CHECK(guest(0, z) == -1 && guest(-1, z) == -1 && guest(INT64_C(2147483648), z) == -1);
    CHECK(shard_index_v1(7, -1, 0, 0, 0, 0, 0, 0, 0) == -1);
    CHECK(shard_index_v1(7, 0, 0, 0, 0, 0, 0, 0, INT64_C(4294967296)) == -1);
    CHECK(shard_index_fold_word_v1(7, 0, 7) == -1 && shard_index_fold_word_v1(-1, 0, 7) == -1);
    CHECK(shard_index_fold_word_v1(0, INT64_C(4294967296), 7) == -1);
    CHECK(shard_count_valid(1) && shard_count_valid(2147483647) && !shard_count_valid(0));
    CHECK(shard_placement_accepts(3, 3) && !shard_placement_accepts(2, 3) && !shard_placement_accepts(0, 0));
    printf("ATTO_STDLIB_SHARD_ROUTE_GUEST_PASS vectors=%d random=200000\n", vectors);
    return 0;
}
