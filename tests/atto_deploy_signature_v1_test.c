/* Which signatures and which files with trusted keys a process accepts.
 * Usage: test <image-signature-vectors-v1.txt> <new directory> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "oreslang/runtime/AttoDeploySignatureV1.h"
#include "oreslang/runtime/AttoDeployStoreV1.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static char file[1024];

static int reads(const char* text, size_t size, AttoDeployTrustV1* trust, size_t* line) {
    FILE* f = fopen(file, "wb");
    CHECK(f && fwrite(text, 1, size, f) == size && fclose(f) == 0);
    return atto_deploy_trust_read_v1(file, trust, line);
}

static int accepts(const char* text, size_t count) {
    AttoDeployTrustV1 trust;
    size_t line;
    const int ok = reads(text, strlen(text), &trust, &line);
    CHECK(ok ? trust.count == count && line == 0 : trust.count == 0);
    return ok;
}

int main(int argc, char** argv) {
    CHECK(argc == 3);
    snprintf(file, sizeof file, "%s/keys", argv[2]);
    FILE* f = fopen(argv[1], "r");
    CHECK(f);
    char row[2048], good[2][256] = {"", ""}, text[4096];
    size_t vectors = 0, accepted = 0, keys = 0;
    AttoDeployTrustV1 trust;
    size_t line;
    while (fgets(row, sizeof row, f)) {
        char name[64], key[256], cohort_hex[256], digest[80], signature[256], cohort[128] = "";
        int want;
        if (row[0] == '#' || row[0] == '\n') continue;
        CHECK(sscanf(row, "%63s %255s %255s %79s %255s %d", name, key, cohort_hex, digest, signature, &want) == 6);
        for (size_t i = 0; cohort_hex[2 * i]; ++i) {
            unsigned byte;
            CHECK(i < sizeof cohort - 1 && sscanf(cohort_hex + 2 * i, "%2x", &byte) == 1);
            cohort[i] = (char)byte;
        }
        uint8_t sha[32];
        CHECK(atto_deploy_unhex_v1(digest, sha));
        /* A key that is not valid stops the start of the process, so it accepts nothing either. */
        snprintf(text, sizeof text, "p256 %s %s\n", key, name);
        const int got = reads(text, strlen(text), &trust, &line) && atto_deploy_signed_v1(&trust, cohort, sha, signature);
        if (got != want) { fprintf(stderr, "%s: %d, want %d\n", name, got, want); return 1; }
        if (got && keys < 2 && strcmp(good[0], key) != 0) snprintf(good[keys++], sizeof good[0], "%s", key);
        ++vectors;
        accepted += (size_t)got;
    }
    fclose(f);
    CHECK(vectors >= 24 && accepted >= 5 && keys == 2);

    /* Files. */
    const char *const a = good[0], *const b = good[1];
#define FILE_IS(count, ...) (snprintf(text, sizeof text, __VA_ARGS__), accepts(text, count))
    CHECK(FILE_IS(1, "p256 %s release", a));
    CHECK(FILE_IS(2, "# who may deploy\n\np256 %s release key of 2027\n#old\np256 %s old\n", a, b));
    CHECK(!FILE_IS(0, "%s", ""));
    CHECK(!FILE_IS(0, "# nobody\n\n"));
    CHECK(!FILE_IS(0, "p256 %s\n", a));
    CHECK(!FILE_IS(0, "p256 %s \n", a));
    CHECK(!FILE_IS(0, "p256  %s release\n", a));
    CHECK(!FILE_IS(0, " p256 %s release\n", a));
    CHECK(!FILE_IS(0, "p384 %s release\n", a));
    CHECK(!FILE_IS(0, "p256 %s release\r\n", a));
    CHECK(!FILE_IS(0, "p256 %s0 release\n", a));
    CHECK(!FILE_IS(0, "p256 %.129s release\n", a));
    CHECK(!FILE_IS(0, "p256 %s release\nhello\n", a));
    CHECK(!reads(text, strlen(text), &trust, &line) && line == 2);
    snprintf(text, sizeof text, "p256 %s release\n", a);
    text[30] = 'A';
    CHECK(!accepts(text, 0));
    text[30] = text[31] = '0';   /* not on the curve */
    CHECK(!accepts(text, 0));
    char many[17 * 160];
    size_t used = 0;
    for (int i = 0; i < 17; ++i) used += (size_t)snprintf(many + used, sizeof many - used, "p256 %s k%d\n", i % 2 ? a : b, i);
    CHECK(!reads(many, used, &trust, &line) && line == 17);
    CHECK(reads(many, (size_t)(strstr(many, " k16") - many) - 135, &trust, &line) && trust.count == 16);
    snprintf(text, sizeof text, "p256 %s release\n", a);
    CHECK(!reads(text, strlen(text) + 1, &trust, &line));   /* a zero byte */
    CHECK(reads(text, strlen(text), &trust, &line));
    CHECK(chmod(file, 0664) == 0 && !atto_deploy_trust_read_v1(file, &trust, &line) && trust.count == 0);
    CHECK(chmod(file, 0602) == 0 && !atto_deploy_trust_read_v1(file, &trust, &line));
    CHECK(chmod(file, 0644) == 0 && atto_deploy_trust_read_v1(file, &trust, &line));
    char* const large = calloc(1, 70000);
    memset(large, '\n', 70000);
    memcpy(large, text, strlen(text));
    CHECK(!reads(large, 70000, &trust, &line) && reads(large, 60000, &trust, &line));
    free(large);
    CHECK(!atto_deploy_trust_read_v1(argv[2], &trust, &line) && !atto_deploy_trust_read_v1("/none/at/all", &trust, &line));
    remove(file);

    /* The record of a promoted image, with and without a signature. */
    const int store = atto_deploy_store_open_v1(argv[2]);
    AttoDeployRecordV1 in = {.base = "b1", .type = "Worker", .starts = 2}, out;
    memset(in.sha, 0xab, sizeof in.sha);
    CHECK(store >= 0 && atto_deploy_store_write_v1(store, "Worker", &in));
    CHECK(atto_deploy_store_read_v1(store, "Worker", &out) == 1 && !out.signature[0] && out.starts == 2);
    memset(in.signature, '5', 128);
    CHECK(atto_deploy_store_write_v1(store, "Worker", &in) && atto_deploy_store_read_v1(store, "Worker", &out) == 1);
    CHECK(strcmp(in.signature, out.signature) == 0 && strcmp(out.base, "b1") == 0 && strcmp(out.type, "Worker") == 0);
    snprintf(file, sizeof file, "%s/Worker.record", argv[2]);
    CHECK((f = fopen(file, "r+")) && fseek(f, -6, SEEK_END) == 0 && fputc('x', f) == 'x' && fclose(f) == 0);
    CHECK(atto_deploy_store_read_v1(store, "Worker", &out) == -1);
    remove(file);
    printf("ATTO_DEPLOY_SIGNATURE_V1_PASS vectors=%zu accepted=%zu\n", vectors, accepted);
    return 0;
}
