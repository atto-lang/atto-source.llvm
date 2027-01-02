/*
 * Digest-checked actor image loading v1 (atto-spec case UPGRADE-04).
 * Usage: test <swap-dir> <v2> <sha> <v3> <sha> <constructor-image> <sha>
 * The digests are computed by the caller with an independent tool.
 * With -DATTO_CONSTRUCTOR_IMAGE this file is instead an image that is not an
 * actor and reports to the host as soon as any of its code runs.
 */
#ifdef ATTO_CONSTRUCTOR_IMAGE
extern void atto_test_image_code_ran(void);
__attribute__((constructor)) static void on_load(void) { atto_test_image_code_ran(); }
#else
#if defined(__linux__) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1 /* truncate */
#endif
#include "oreslang/runtime/AttoActorDeployV1.h"
#include "oreslang/runtime/AttoImageFileV1.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ATTO_IMAGE_DIGEST_FAIL line %d: %s\n", __LINE__, #x); abort(); } } while (0)

static int code_ran;
__attribute__((visibility("default"))) void atto_test_image_code_ran(void) { ++code_ran; }

static void parse(const char* hex, uint8_t out[32]) {
    CHECK(strlen(hex) == 64);
    for (int i = 0; i < 32; ++i) { unsigned v; CHECK(sscanf(hex + 2 * i, "%2x", &v) == 1); out[i] = (uint8_t)v; }
}
static void copy(const char* from, const char* to) {
    FILE *in = fopen(from, "rb"), *out = fopen(to, "wb");
    CHECK(in && out);
    char buffer[65536];
    size_t n;
    while ((n = fread(buffer, 1, sizeof buffer, in)) > 0) CHECK(fwrite(buffer, 1, n, out) == n);
    CHECK(!ferror(in) && fclose(out) == 0 && fclose(in) == 0);
}
static long size_of(const char* path) {
    struct stat st;
    CHECK(stat(path, &st) == 0);
    return (long)st.st_size;
}
/* First reply to message 5: v2 counts double (10), v3 replies negative (-5). */
static int64_t reply(const AttoActorImageV1* image) {
    const OresSourceActorId a = oreslang_source_actor_spawn_id(atto_actor_image_init_v1(image),
        atto_actor_image_handler_v1(image), atto_actor_image_abi_v1(image)->slot_capacity);
    OresSourceActorMessageReceipt r;
    CHECK(oreslang_source_actor_wait_ready_blocking_id(a) == ORES_SOURCE_ACTOR_STARTUP_READY);
    CHECK(oreslang_source_actor_try_send_id(a, 5));
    do {
        struct timespec t = {0, 200000};
        nanosleep(&t, NULL);
        CHECK(oreslang_source_actor_message_receipt_id(a, &r));
    } while (!r.processed_callbacks);
    oreslang_source_actor_stop_id(a);
    return r.last_success_result;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static const char *swap_v2, *swap_v3, *swap_path;
static atomic_int stop;
static void* swapper(void* arg) {
    char next[4096];
    (void)arg;
    snprintf(next, sizeof next, "%s.next", swap_path);
    for (int i = 0; !atomic_load(&stop); ++i) {
        copy(i % 2 ? swap_v2 : swap_v3, next);
        CHECK(rename(next, swap_path) == 0);
    }
    return NULL;
}

int main(int argc, char** argv) {
    CHECK(argc == 8);
    const char *dir = argv[1], *v2 = argv[2], *v3 = argv[4], *constructor = argv[6];
    uint8_t d2[32], d3[32], dc[32], wrong[32];
    parse(argv[3], d2); parse(argv[5], d3); parse(argv[7], dc);
    AttoActorImageV1 *a = NULL, *b = NULL;

    /* A mismatch is refused before any code in the file runs. */
    memcpy(wrong, dc, 32);
    wrong[31] ^= 1;
    CHECK(atto_actor_image_load_verified_v1(constructor, wrong, "Counter", &a) == ATTO_DEPLOY_INVALID_ARTIFACT);
    CHECK(!a && code_ran == 0);
    CHECK(atto_actor_image_load_verified_v1(constructor, dc, "Counter", &a) == ATTO_DEPLOY_INVALID_ARTIFACT);
    CHECK(!a && code_ran == 1);                 /* right digest: loaded, then refused as not an actor */
    CHECK(atto_actor_image_load_verified_v1(v2, d3, "Counter", &a) == ATTO_DEPLOY_INVALID_ARTIFACT);
    CHECK(atto_actor_image_load_verified_v1(v2, NULL, "Counter", &a) == ATTO_DEPLOY_INVALID_ARGUMENT);
    CHECK(atto_actor_image_load_verified_v1(dir, d2, "Counter", &a) == ATTO_DEPLOY_INVALID_ARTIFACT);
    char path[4096];
    snprintf(path, sizeof path, "%s/fifo", dir);
    CHECK(mkfifo(path, 0600) == 0);
    CHECK(atto_actor_image_load_verified_v1(path, d2, "Counter", &a) == ATTO_DEPLOY_INVALID_ARTIFACT);

    /* A file whose end is missing is refused, also when the digest is that of
     * the cut file. Without a check Linux kills the process with SIGBUS. */
    snprintf(path, sizeof path, "%s/cut", dir);
    const long whole = size_of(v2), cuts[] = {1, 63, 64, 200, 4096};
    for (size_t i = 0; i < sizeof cuts / sizeof cuts[0]; ++i) {
        CHECK(cuts[i] < whole);
        copy(v2, path);
        CHECK(truncate(path, cuts[i]) == 0 && atto_file_sha256_v1(path, wrong));
        CHECK(atto_actor_image_load_verified_v1(path, wrong, "Counter", &a) == ATTO_DEPLOY_INVALID_ARTIFACT && !a);
    }
    /* Further on, a cut may only lose what the loader does not need. */
    for (int eighths = 1; eighths < 8; ++eighths) {
        copy(v2, path);
        CHECK(truncate(path, whole / 8 * eighths) == 0 && atto_file_sha256_v1(path, wrong));
        if (atto_actor_image_load_verified_v1(path, wrong, "Counter", &a) != ATTO_DEPLOY_OK) continue;
        CHECK(reply(a) == 10 && atto_actor_image_retire_v1(a) == ATTO_DEPLOY_OK);
        a = NULL;
    }

    /* Overwriting the file in place does not touch a loaded image, and the
     * same path can then supply a different version. */
    snprintf(path, sizeof path, "%s/image", dir);
    copy(v2, path);
    CHECK(atto_actor_image_load_verified_v1(path, d2, "Counter", &a) == ATTO_DEPLOY_OK);
    CHECK(memcmp(atto_actor_image_sha256_v1(a), d2, 32) == 0);
    copy(v3, path);
    CHECK(reply(a) == 10);
    CHECK(atto_actor_image_load_verified_v1(path, d2, "Counter", &b) == ATTO_DEPLOY_INVALID_ARTIFACT);
    CHECK(atto_actor_image_load_verified_v1(path, d3, "Counter", &b) == ATTO_DEPLOY_OK);
    CHECK(reply(b) == -5 && reply(a) == 10);
    CHECK(atto_actor_image_retire_v1(a) == ATTO_DEPLOY_OK && atto_actor_image_retire_v1(b) == ATTO_DEPLOY_OK);

    /* The file changes while it is being loaded: whatever loads is what was asked for. */
    swap_v2 = v2; swap_v3 = v3; swap_path = path;
    pthread_t t;
    CHECK(pthread_create(&t, NULL, swapper, NULL) == 0);
    int loaded = 0, refused = 0;
    double load_ms = 0;
    for (int i = 0; i < 2000 && (loaded < 8 || refused < 8); ++i) {
        AttoActorImageV1* image;
        const int want_v2 = i % 2;
        const double began = now_ms();
        const AttoDeployStatusV1 st = atto_actor_image_load_verified_v1(path, want_v2 ? d2 : d3, "Counter", &image);
        if (st == ATTO_DEPLOY_INVALID_ARTIFACT) { ++refused; continue; }
        load_ms += now_ms() - began;
        CHECK(st == ATTO_DEPLOY_OK);
        CHECK(reply(image) == (want_v2 ? 10 : -5));
        CHECK(atto_actor_image_retire_v1(image) == ATTO_DEPLOY_OK);
        ++loaded;
    }
    atomic_store(&stop, 1);
    pthread_join(t, NULL);
    CHECK(loaded >= 8 && refused >= 8);
    printf("ATTO_IMAGE_DIGEST_V1_PASS mismatch_ran_code=0 swapped_loads=%d swapped_refusals=%d mean_load_ms=%.2f\n",
           loaded, refused, load_ms / loaded);
    return 0;
}
#endif
