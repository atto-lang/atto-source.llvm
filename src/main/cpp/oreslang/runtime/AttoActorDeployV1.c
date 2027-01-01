/*
 * Atto actor deployment v1 — see AttoActorDeployV1.h for the contract.
 * Control plane only: allocations here happen on the controller thread or in
 * a lease release (outside guest turns), never inside a compiled receiver.
 */
#if defined(__linux__)
#define _GNU_SOURCE   /* memfd_create, file seals */
#else
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE   /* mkdtemp */
#endif
#include "oreslang/runtime/AttoActorDeployV1.h"
#include "oreslang/runtime/AttoElfWholeV1.h"
#include "oreslang/runtime/AttoImageFileV1.h"
#include "oreslang/runtime/AttoImageIdentityV1.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- SHA-256 (image identity) --------------------------------- */

typedef struct { uint32_t h[8]; uint64_t bytes; uint8_t buf[64]; size_t used; } Sha256;

static const uint32_t K256[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(Sha256* s, const uint8_t* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
        w[i] = (uint32_t)p[4*i] << 24 | (uint32_t)p[4*i+1] << 16 | (uint32_t)p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = ROR(w[i-15], 7) ^ ROR(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROR(w[i-2], 17) ^ ROR(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t t1 = h + (ROR(e,6) ^ ROR(e,11) ^ ROR(e,25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a,2) ^ ROR(a,13) ^ ROR(a,22)) + ((a & b) ^ (a & c) ^ (b & c));
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d; s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}

static void sha256_init(Sha256* s) {
    static const uint32_t iv[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                                   0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    memcpy(s->h, iv, sizeof iv); s->bytes = 0; s->used = 0;
}

static void sha256_update(Sha256* s, const uint8_t* p, size_t n) {
    s->bytes += n;
    while (n) {
        size_t take = 64 - s->used; if (take > n) take = n;
        memcpy(s->buf + s->used, p, take); s->used += take; p += take; n -= take;
        if (s->used == 64) { sha256_block(s, s->buf); s->used = 0; }
    }
}

static void sha256_final(Sha256* s, uint8_t out[32]) {
    const uint64_t bits = s->bytes * 8;
    const uint8_t one = 0x80, zero = 0;
    sha256_update(s, &one, 1);
    while (s->used != 56) sha256_update(s, &zero, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; ++i) len[i] = (uint8_t)(bits >> (56 - 8*i));
    sha256_update(s, len, 8);
    for (int i = 0; i < 8; ++i) {
        out[4*i] = (uint8_t)(s->h[i] >> 24); out[4*i+1] = (uint8_t)(s->h[i] >> 16);
        out[4*i+2] = (uint8_t)(s->h[i] >> 8); out[4*i+3] = (uint8_t)s->h[i];
    }
}

/* ---- loading exactly the bytes that were hashed ------------------------- */

#define IMAGE_MAX_BYTES ((off_t)256 << 20)

/* Read a regular file whole. *bytes is malloc'd. */
static int read_file(const char* path, uint8_t** bytes, size_t* size) {
    struct stat st;
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);   /* never block on a FIFO */
    if (fd < 0) return 0;
    uint8_t* data = NULL;
    size_t used = 0;
    int ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= IMAGE_MAX_BYTES
        && (data = (uint8_t*)malloc((size_t)st.st_size)) != NULL;
    while (ok && used < (size_t)st.st_size) {
        const ssize_t n = read(fd, data + used, (size_t)st.st_size - used);
        if (n > 0) used += (size_t)n;
        else if (n == 0 || errno != EINTR) ok = 0;
    }
    close(fd);
    if (!ok) { free(data); return 0; }
    *bytes = data;
    *size = used;
    return 1;
}

static int write_all(int fd, const uint8_t* bytes, size_t size) {
    for (size_t done = 0; done < size;) {
        const ssize_t n = write(fd, bytes + done, size - done);
        if (n > 0) done += (size_t)n;
        else if (n == 0 || errno != EINTR) return 0;
    }
    return 1;
}

/* dlopen a private copy: a sealed memory file on Linux, elsewhere a file in a
 * directory only this user can enter, removed once mapped. The loader returns
 * an already loaded library when names match, so every name is unique. */
static void* open_copy(const uint8_t* bytes, size_t size) {
    if (atto_elf_is_cut_short_v1(bytes, size)) return NULL;
    static atomic_uint_fast64_t copies = 0;
    const char* tmp = getenv("TMPDIR");
    char directory[PATH_MAX], name[PATH_MAX];
    int n = snprintf(directory, sizeof directory, "%s/atto-image-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (n < 0 || (size_t)n >= sizeof directory || !mkdtemp(directory)) return NULL;
    n = snprintf(name, sizeof name, "%s/%llu.image", directory,
                 (unsigned long long)atomic_fetch_add_explicit(&copies, 1, memory_order_relaxed));
    void* dl = NULL;
    int fd = -1;
    if (n > 0 && (size_t)n < sizeof name) {
#if defined(__linux__)
        char target[64];
        fd = memfd_create("atto-actor-image", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        snprintf(target, sizeof target, "/proc/self/fd/%d", fd);
        if (fd >= 0 && write_all(fd, bytes, size)
            && fcntl(fd, F_ADD_SEALS, F_SEAL_SEAL | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE) == 0
            && symlink(target, name) == 0)
            dl = dlopen(name, RTLD_NOW | RTLD_LOCAL);
#else
        fd = open(name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0500);
        if (fd >= 0 && write_all(fd, bytes, size)) dl = dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
        if (fd >= 0) close(fd);
        unlink(name);
    }
    rmdir(directory);
    return dl;
}

static int read_digested(const char* path, uint8_t** bytes, size_t* size, uint8_t digest[32]) {
    Sha256 sha;
    if (!read_file(path, bytes, size)) return 0;
    sha256_init(&sha);
    sha256_update(&sha, *bytes, *size);
    sha256_final(&sha, digest);
    return 1;
}

void* atto_image_open_verified_v1(const char* path, const uint8_t sha256[32]) {
    uint8_t *bytes, digest[32];
    size_t size;
    if (!path || !sha256 || !read_digested(path, &bytes, &size, digest)) return NULL;
    void* library = memcmp(digest, sha256, sizeof digest) == 0 ? open_copy(bytes, size) : NULL;
    free(bytes);
    return library;
}

int atto_file_sha256_v1(const char* path, uint8_t out[32]) {
    uint8_t* bytes;
    size_t size;
    if (!path || !read_digested(path, &bytes, &size, out)) return 0;
    free(bytes);
    return 1;
}

/* ---- images ------------------------------------------------------------ */

struct AttoActorImageV1 {
    uint64_t id;
    void* dl;                         /* NULL for static image */
    AttoActorCodeAbiV1 abi;
    OresSourceActorInit init;
    OresSourceActorMessage on_message;
    uint8_t sha256[32];
    atomic_uint_fast64_t leases;      /* actor code-route leases */
    atomic_uint_fast64_t cohort_refs;
    /* Compiler field table (count word + 5 words per field) or NULL. */
    uint64_t* fields;
    const AttoActorMigrationsV1* migrations; /* written blocks, in the image itself, or NULL */
    /* Derived migration INTO this image, fixed at staging: for each of its
     * fields the source field index (or -1) and the constant initializer.
     * Owned by the image, so it outlives every pending route leasing it. */
    uint64_t plan_from_schema;
    uint64_t plan_from_fields;
    int64_t* plan_src;
    int64_t* plan_init;
    unsigned char* plan_mutable;
};

/* A written block applied to one route. `in` and `out` map its header order to
 * the field order of the image whose schema the header names. */
typedef struct {
    AttoActorStateMigrateV1 run;      /* NULL: no written block */
    AttoActorImageV1* code;           /* leased until `run` has returned */
    uint64_t in_count, out_count;
    uint16_t in[ATTO_ACTOR_MIGRATION_FIELDS_MAX], out[ATTO_ACTOR_MIGRATION_FIELDS_MAX];
    unsigned char mutable_fields[ATTO_ACTOR_MIGRATION_FIELDS_MAX];
} WrittenMigration;

typedef struct {
    AttoActorCodeLeaseV1 base;        /* must stay first */
    AttoActorImageV1* image;
    WrittenMigration written;         /* the route's own copy, so nothing outlives it */
} ImageLease;

static atomic_uint_fast64_t last_image_id = 0;

/* The block's code may be in the image the actor is leaving, and that image can
 * lose its last lease before the actor adopts the new one. */
static void written_code_release(WrittenMigration* w) {
    if (w->code) atomic_fetch_sub_explicit(&w->code->leases, 1, memory_order_acq_rel);
    w->code = NULL;
}

static void image_lease_release(AttoActorCodeLeaseV1* raw) {
    ImageLease* lease = (ImageLease*)raw;
    written_code_release(&lease->written);
    atomic_fetch_sub_explicit(&lease->image->leases, 1, memory_order_acq_rel);
    free(lease);
}

static ImageLease* image_lease_new(AttoActorImageV1* image) {
    ImageLease* lease = (ImageLease*)calloc(1, sizeof *lease);
    if (!lease) return NULL;
    lease->base.release = image_lease_release;
    lease->image = image;
    atomic_fetch_add_explicit(&image->leases, 1, memory_order_acq_rel);
    return lease;
}

static int abi_well_formed(const AttoActorCodeAbiV1* abi) {
    return abi && abi->magic == ATTO_ACTOR_CODE_ABI_MAGIC
        && abi->abi_version == ATTO_ACTOR_CODE_ABI_VERSION
        && abi->field_count >= 1 && abi->field_count <= 4096
        && abi->slot_capacity >= abi->field_count && abi->slot_capacity <= 4096
        && (abi->flags & ~ATTO_ACTOR_CODE_FLAG_TASK_PROFILE) == 0
        && abi->supervisor_protocol_id != 0;
}

static int type_name_ok(const char* t) {
    if (!t || !*t || strlen(t) > 200) return 0;
    for (const char* p = t; *p; ++p) {
        const char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

#define FIELD_WORDS 5u

/* Copy a compiler field table after validating it against the descriptor. */
static int copy_fields(AttoActorImageV1* image, const uint64_t* table) {
    if (!table) return 1;
    if (table[0] != image->abi.field_count) return 0;
    for (uint64_t i = 0; i < table[0]; ++i) {
        const uint64_t* f = table + 1 + i * FIELD_WORDS;
        if (f[1] > 2 || f[2] > 1 || f[3] > 1) return 0;
    }
    const size_t words = 1 + (size_t)table[0] * FIELD_WORDS;
    image->fields = (uint64_t*)malloc(words * sizeof(uint64_t));
    if (!image->fields) return 0;
    memcpy(image->fields, table, words * sizeof(uint64_t));
    return 1;
}

/* The table stays in the image; only its shape is checked here. */
static int use_migrations(AttoActorImageV1* image, const AttoActorMigrationsV1* m) {
    if (!m) return 1;
    if (!image->fields || m->count == 0 || m->count > 64
        || image->fields[0] > ATTO_ACTOR_MIGRATION_FIELDS_MAX) return 0;
    for (uint64_t i = 0; i < m->count; ++i) {
        const AttoActorMigrationV1* e = &m->entries[i];
        if (e->reverse > 1 || !e->run || !e->fields || e->field_count == 0
            || e->field_count > ATTO_ACTOR_MIGRATION_FIELDS_MAX) return 0;
        for (uint64_t f = 0; f < e->field_count; ++f) {
            if (e->fields[2 * f + 1] > 2) return 0;
            for (uint64_t g = 0; g < f; ++g)
                if (e->fields[2 * g] == e->fields[2 * f]) return 0;
        }
    }
    image->migrations = m;
    return 1;
}

static void image_free(AttoActorImageV1* image) {
    free(image->fields);
    free(image->plan_src);
    free(image->plan_init);
    free(image->plan_mutable);
    free(image);
}

static AttoActorImageV1* image_new(void) {
    AttoActorImageV1* image = (AttoActorImageV1*)calloc(1, sizeof *image);
    if (!image) return NULL;
    if (!atto_image_identity_claim_v1(&last_image_id, &image->id)) {
        free(image);
        return NULL;
    }
    atomic_init(&image->leases, 0);
    atomic_init(&image->cohort_refs, 0);
    return image;
}

AttoDeployStatusV1 atto_actor_image_static_v1(
        const char* actor_type, const AttoActorCodeAbiV1* abi, const uint64_t* fields_table,
        OresSourceActorInit init, OresSourceActorMessage on_message,
        AttoActorImageV1** out) {
    if (!out || !type_name_ok(actor_type) || !init || !on_message) return ATTO_DEPLOY_INVALID_ARGUMENT;
    if (!abi_well_formed(abi)) return ATTO_DEPLOY_INVALID_ARTIFACT;
    AttoActorImageV1* image = image_new();
    if (!image) return ATTO_DEPLOY_RESOURCE_LIMIT;
    image->abi = *abi;
    image->init = init;
    image->on_message = on_message;
    if (!copy_fields(image, fields_table)) { image_free(image); return ATTO_DEPLOY_INVALID_ARTIFACT; }
    *out = image;
    return ATTO_DEPLOY_OK;
}

AttoDeployStatusV1 atto_actor_image_static_migrations_v1(
        AttoActorImageV1* image, const AttoActorMigrationsV1* migrations) {
    if (!image || !migrations || image->dl || image->migrations
        || atomic_load_explicit(&image->cohort_refs, memory_order_acquire))
        return ATTO_DEPLOY_INVALID_ARGUMENT;
    return use_migrations(image, migrations) ? ATTO_DEPLOY_OK : ATTO_DEPLOY_INVALID_ARTIFACT;
}

static AttoDeployStatusV1 image_load(
        const char* path, const uint8_t* expected, const char* actor_type, AttoActorImageV1** out) {
    if (!out || !path || !type_name_ok(actor_type)) return ATTO_DEPLOY_INVALID_ARGUMENT;
    uint8_t* bytes;
    size_t size;
    uint8_t digest[32];
    if (!read_digested(path, &bytes, &size, digest)) return ATTO_DEPLOY_INVALID_ARTIFACT;
    void* dl = expected && memcmp(digest, expected, sizeof digest) != 0 ? NULL : open_copy(bytes, size);
    free(bytes);
    if (!dl) return ATTO_DEPLOY_INVALID_ARTIFACT;
    char name[256];
    snprintf(name, sizeof name, "atto_actor_%s_abi_v1", actor_type);
    const AttoActorCodeAbiV1* abi = (const AttoActorCodeAbiV1*)dlsym(dl, name);
    snprintf(name, sizeof name, "oreslang_actor_%s_init", actor_type);
    void* init = dlsym(dl, name);
    snprintf(name, sizeof name, "oreslang_actor_%s_on_message", actor_type);
    void* handler = dlsym(dl, name);
    snprintf(name, sizeof name, "atto_actor_%s_fields_v1", actor_type);
    const uint64_t* fields_table = (const uint64_t*)dlsym(dl, name);
    snprintf(name, sizeof name, "atto_actor_%s_migrations_v1", actor_type);
    const AttoActorMigrationsV1* migrations = (const AttoActorMigrationsV1*)dlsym(dl, name);
    if (!abi_well_formed(abi) || !init || !handler) { dlclose(dl); return ATTO_DEPLOY_INVALID_ARTIFACT; }
    AttoActorImageV1* image = image_new();
    if (!image) { dlclose(dl); return ATTO_DEPLOY_RESOURCE_LIMIT; }
    image->dl = dl;
    image->abi = *abi;
    /* POSIX guarantees dlsym object/function pointer round-trips. */
    memcpy(&image->init, &init, sizeof init);
    memcpy(&image->on_message, &handler, sizeof handler);
    memcpy(image->sha256, digest, 32);
    if (!copy_fields(image, fields_table) || !use_migrations(image, migrations)) {
        image_free(image);
        dlclose(dl);
        return ATTO_DEPLOY_INVALID_ARTIFACT;
    }
    *out = image;
    return ATTO_DEPLOY_OK;
}

AttoDeployStatusV1 atto_actor_image_load_v1(
        const char* path, const char* actor_type, AttoActorImageV1** out) {
    return image_load(path, NULL, actor_type, out);
}

AttoDeployStatusV1 atto_actor_image_load_verified_v1(
        const char* path, const uint8_t expected_sha256[32], const char* actor_type,
        AttoActorImageV1** out) {
    return expected_sha256 ? image_load(path, expected_sha256, actor_type, out) : ATTO_DEPLOY_INVALID_ARGUMENT;
}

const AttoActorCodeAbiV1* atto_actor_image_abi_v1(const AttoActorImageV1* i) { return i ? &i->abi : NULL; }
const uint8_t* atto_actor_image_sha256_v1(const AttoActorImageV1* i) { return i ? i->sha256 : NULL; }
uint64_t atto_actor_image_id_v1(const AttoActorImageV1* i) { return i ? i->id : 0; }
uint64_t atto_actor_image_leases_v1(const AttoActorImageV1* i) {
    return i ? atomic_load_explicit(&((AttoActorImageV1*)i)->leases, memory_order_acquire) : 0;
}
OresSourceActorInit atto_actor_image_init_v1(const AttoActorImageV1* i) { return i ? i->init : NULL; }
OresSourceActorMessage atto_actor_image_handler_v1(const AttoActorImageV1* i) { return i ? i->on_message : NULL; }

AttoDeployStatusV1 atto_actor_image_retire_v1(AttoActorImageV1* image) {
    if (!image) return ATTO_DEPLOY_INVALID_ARGUMENT;
    if (atomic_load_explicit(&image->leases, memory_order_acquire)
        || atomic_load_explicit(&image->cohort_refs, memory_order_acquire))
        return ATTO_DEPLOY_BUSY;
    if (image->dl) dlclose(image->dl);
    image_free(image);
    return ATTO_DEPLOY_OK;
}

/* ---- routing ------------------------------------------------------------ */

uint64_t atto_deploy_text_key_v1(const char* text, size_t bytes) {
    uint8_t digest[32];
    uint64_t key = 0;
    Sha256 s;
    sha256_init(&s);
    if (bytes) sha256_update(&s, (const uint8_t*)text, bytes);
    sha256_final(&s, digest);
    for (int i = 0; i < 8; ++i) key = key << 8 | digest[i];
    return key;
}

uint32_t atto_deploy_bucket_v1(uint64_t salt, uint64_t key) {
    uint64_t z = (key ^ salt) + UINT64_C(0x9e3779b97f4a7c15);
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    z ^= z >> 31;
    return (uint32_t)(z % ATTO_DEPLOY_BPS_TOTAL);
}

typedef struct {
    OresSourceActorId actor;
    uint64_t key;
    uint32_t bucket;
    int on_candidate;
    uint64_t generation;
    uint64_t failed_baseline;
    /* Rollout evidence already counted for the current candidate route. */
    uint64_t seen_ok;
    uint64_t seen_failed;
    int fault_counted;
    int only_reassigned;   /* this incarnation was dead when routed: it never got the image */
    uint64_t before_schema; /* schema it keeps if its latest migration fails */
} Member;

struct AttoActorCohortV1 {
    pthread_mutex_t mutex;
    AttoActorImageV1* stable;
    AttoActorImageV1* candidate;
    uint64_t salt;
    uint64_t epoch;
    uint32_t candidate_bps;
    int candidate_migrates;           /* staged candidate changes the state schema */
    int candidate_returns;            /* ... and a written block leads back to stable */
    uint64_t migration_budget;        /* per-actor staged-byte reservation, UINT64_MAX = none */
    struct {
        AttoCanaryPhaseV1 phase;
        AttoCanaryPolicyV1 policy;
        uint32_t step;
        uint64_t step_start, last_tick;
        uint64_t samples, failures;
        int fenced;
        int waiting, released;        /* held: this step passed; its controller let it go */
    } canary;
    AttoDeployReceiptsV1 operations;
    size_t size, capacity;
    Member members[];
};

static void image_ref(AttoActorImageV1* i) { atomic_fetch_add_explicit(&i->cohort_refs, 1, memory_order_acq_rel); }
static void image_unref(AttoActorImageV1* i) { atomic_fetch_sub_explicit(&i->cohort_refs, 1, memory_order_acq_rel); }

AttoDeployStatusV1 atto_actor_cohort_open_v1(
        AttoActorImageV1* stable, uint64_t salt, size_t capacity, AttoActorCohortV1** out) {
    if (!stable || !out || capacity == 0 || capacity > 1u << 20) return ATTO_DEPLOY_INVALID_ARGUMENT;
    if (stable->abi.flags & ATTO_ACTOR_CODE_FLAG_TASK_PROFILE) return ATTO_DEPLOY_INCOMPATIBLE;
    AttoActorCohortV1* c = (AttoActorCohortV1*)calloc(1, sizeof *c + capacity * sizeof(Member));
    if (!c) return ATTO_DEPLOY_RESOURCE_LIMIT;
    if (atto_deploy_receipts_open_v1(&c->operations) != ATTO_DEPLOY_OK) {
        free(c);
        return ATTO_DEPLOY_RESOURCE_LIMIT;
    }
    pthread_mutex_init(&c->mutex, NULL);
    c->stable = stable;
    image_ref(stable);
    c->salt = salt;
    c->epoch = 1;
    c->capacity = capacity;
    c->migration_budget = UINT64_MAX;
    *out = c;
    return ATTO_DEPLOY_OK;
}

static uint64_t failed_count(OresSourceActorId actor) {
    OresSourceActorMessageReceipt r;
    return oreslang_source_actor_message_receipt_id(actor, &r) ? r.failed_messages : 0;
}

AttoDeployStatusV1 atto_actor_cohort_add_v1(
        AttoActorCohortV1* c, OresSourceActorId actor, uint64_t key) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    uint64_t published = 0, adopted = 0;
    if (!atto_source_actor_code_generation_v1(actor, &published, &adopted) || published != 1)
        return ATTO_DEPLOY_BAD_MEMBER;
    pthread_mutex_lock(&c->mutex);
    AttoDeployStatusV1 st = ATTO_DEPLOY_OK;
    if (c->size == c->capacity) st = ATTO_DEPLOY_RESOURCE_LIMIT;
    else if (c->candidate_bps != 0) st = ATTO_DEPLOY_BUSY; /* join only while candidate has no traffic */
    for (size_t i = 0; st == ATTO_DEPLOY_OK && i < c->size; ++i)
        if (c->members[i].actor == actor) st = ATTO_DEPLOY_INVALID_ARGUMENT;
    if (st == ATTO_DEPLOY_OK) {
        c->members[c->size++] = (Member){.actor = actor, .key = key,
            .bucket = atto_deploy_bucket_v1(c->salt, key), .generation = 1,
            .failed_baseline = failed_count(actor)};
    }
    pthread_mutex_unlock(&c->mutex);
    return st;
}

static void reset_evidence(Member* m) {
    m->seen_ok = m->seen_failed = 0;
    m->fault_counted = 0;
}

AttoDeployStatusV1 atto_actor_cohort_restart_member_v1(
        AttoActorCohortV1* c, OresSourceActorId failed, AttoDeployRestartV1* out) {
    if (!c || !out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    AttoDeployStatusV1 st = ATTO_DEPLOY_BAD_MEMBER;
    for (size_t i = 0; i < c->size; ++i) {
        Member* m = &c->members[i];
        if (m->actor != failed) continue;
        /* The failed incarnation must be gone: a supervisor restarts only
         * after it has observed the child's terminal notice and joined it. */
        uint64_t published = 0, adopted = 0;
        if (atto_source_actor_code_generation_v1(failed, &published, &adopted)) {
            st = ATTO_DEPLOY_BUSY;
            break;
        }
        AttoActorImageV1* image = m->on_candidate ? c->candidate : c->stable;
        ImageLease* lease = image_lease_new(image);
        if (!lease) { st = ATTO_DEPLOY_RESOURCE_LIMIT; break; }
        const OresSourceActorId fresh = atto_source_actor_spawn_leased_v1(
            image->init, image->on_message, image->abi.slot_capacity, &lease->base);
        /* Losing a candidate incarnation is a rollout failure unless its
         * fault was already counted; no healthy explanation is assumed. */
        if (m->on_candidate && c->canary.phase == ATTO_CANARY_RUNNING && !m->fault_counted)
            c->canary.failures++;
        reset_evidence(m);
        m->only_reassigned = 0;
        m->actor = fresh;
        m->generation = 1;
        m->failed_baseline = 0;
        *out = (AttoDeployRestartV1){failed, fresh, image->id, m->on_candidate, c->epoch};
        st = ATTO_DEPLOY_OK;
        break;
    }
    pthread_mutex_unlock(&c->mutex);
    return st;
}

/* Same DATA protocol and parent CONTROL contract, synchronous profile. */
static int seam_compatible(const AttoActorImageV1* a, const AttoActorImageV1* b) {
    return a->abi.supervisor_protocol_id == b->abi.supervisor_protocol_id
        && a->abi.protocol_id == b->abi.protocol_id
        && a->abi.flags == 0 && b->abi.flags == 0;
}

/* Code-only: identical state schema and heap layout. */
static int code_only(const AttoActorImageV1* a, const AttoActorImageV1* b) {
    return seam_compatible(a, b)
        && a->abi.field_count == b->abi.field_count
        && a->abi.slot_capacity == b->abi.slot_capacity
        && a->abi.state_schema_id == b->abi.state_schema_id;
}

/* Header names exactly the fields of `image`? Then at[h] is the field index of
 * header entry h. */
static int header_matches(const AttoActorMigrationV1* e, const AttoActorImageV1* image, uint16_t* at) {
    if (!image->fields || image->fields[0] != e->field_count) return 0;
    for (uint64_t h = 0; h < e->field_count; ++h) {
        uint64_t i = 0;
        for (; i < e->field_count; ++i) {
            const uint64_t* f = image->fields + 1 + i * FIELD_WORDS;
            if (f[0] == e->fields[2 * h] && f[1] == e->fields[2 * h + 1]) break;
        }
        if (i == e->field_count) return 0;
        at[h] = (uint16_t)i;          /* header names are distinct, so this is a bijection */
    }
    return 1;
}

/* The block that leads from `from` to `to`: `upgrade from` in the target, or
 * else `downgrade to` in the source. A written block wins over the derived
 * rules. Takes no lease; route_member does. */
static int find_written(AttoActorImageV1* from, AttoActorImageV1* to, WrittenMigration* out) {
    for (int reverse = 0; reverse < 2; ++reverse) {
        AttoActorImageV1* owner = reverse ? from : to;
        AttoActorImageV1* named = reverse ? to : from;
        const AttoActorMigrationsV1* m = owner->migrations;
        for (uint64_t i = 0; m && i < m->count; ++i) {
            const AttoActorMigrationV1* e = &m->entries[i];
            WrittenMigration w = {.run = e->run, .code = owner};
            if (e->reverse != (uint64_t)reverse || !header_matches(e, named, reverse ? w.out : w.in)) continue;
            uint16_t* own = reverse ? w.in : w.out;
            for (uint16_t f = 0; f < owner->fields[0]; ++f) own[f] = f;
            w.in_count = from->fields[0];
            w.out_count = to->fields[0];
            for (uint64_t f = 0; f < w.out_count; ++f)
                w.mutable_fields[f] = (unsigned char)(to->fields + 1 + f * FIELD_WORDS)[2];
            *out = w;
            return 1;
        }
    }
    return 0;
}

/* AttoActorStateMigrateV1 over the route's own copy of a written block. */
static int written_migrate(void* context, const int64_t* old_fields, uint64_t old_count,
                           int64_t* new_fields, uint64_t new_count) {
    WrittenMigration* w = (WrittenMigration*)context;
    if (!w || !w->run || old_count != w->in_count || new_count != w->out_count) return 1;
    int64_t in[ATTO_ACTOR_MIGRATION_FIELDS_MAX] = {0}, out[ATTO_ACTOR_MIGRATION_FIELDS_MAX] = {0};
    for (uint64_t i = 0; i < old_count; ++i) in[i] = old_fields[w->in[i]];
    const int failed = w->run(NULL, in, old_count, out, new_count);
    for (uint64_t i = 0; !failed && i < new_count; ++i) new_fields[w->out[i]] = out[i];
    written_code_release(w);
    return failed;
}

/* Derive the migration from `from` into `to` (atto-spec #662 s3, #684):
 * carry fields with the same name id and type; a new field takes its
 * compile-time constant initializer; a field of `from` missing in `to`
 * (removed or renamed) or a retyped field is refused. Writes the plan into
 * `to`; an existing plan from a different source schema is a conflict. */
static AttoDeployStatusV1 derive_plan(const AttoActorImageV1* from, AttoActorImageV1* to) {
    if (!from->fields || !to->fields) return ATTO_DEPLOY_INCOMPATIBLE;
    if (to->plan_src) {
        return to->plan_from_schema == from->abi.state_schema_id
               && to->plan_from_fields == from->abi.field_count
            ? ATTO_DEPLOY_OK : ATTO_DEPLOY_INCOMPATIBLE;
    }
    const uint64_t n_from = from->fields[0], n_to = to->fields[0];
    /* Every source field must survive under its own name and type. */
    for (uint64_t i = 0; i < n_from; ++i) {
        const uint64_t* f = from->fields + 1 + i * FIELD_WORDS;
        int found = 0;
        for (uint64_t j = 0; j < n_to && !found; ++j) {
            const uint64_t* g = to->fields + 1 + j * FIELD_WORDS;
            if (g[0] == f[0]) {
                if (g[1] != f[1]) return ATTO_DEPLOY_INCOMPATIBLE; /* retyped */
                found = 1;
            }
        }
        if (!found) return ATTO_DEPLOY_INCOMPATIBLE;           /* removed / renamed */
    }
    int64_t* src = (int64_t*)calloc(n_to, sizeof(int64_t));
    int64_t* init = (int64_t*)calloc(n_to, sizeof(int64_t));
    unsigned char* mut = (unsigned char*)calloc(n_to, 1);
    if (!src || !init || !mut) { free(src); free(init); free(mut); return ATTO_DEPLOY_RESOURCE_LIMIT; }
    for (uint64_t j = 0; j < n_to; ++j) {
        const uint64_t* g = to->fields + 1 + j * FIELD_WORDS;
        src[j] = -1;
        for (uint64_t i = 0; i < n_from; ++i)
            if ((from->fields + 1 + i * FIELD_WORDS)[0] == g[0]) src[j] = (int64_t)i;
        if (src[j] < 0 && !g[3]) {                              /* no constant initializer */
            free(src); free(init); free(mut);
            return ATTO_DEPLOY_INCOMPATIBLE;
        }
        init[j] = (int64_t)g[4];
        mut[j] = (unsigned char)g[2];
    }
    to->plan_src = src;
    to->plan_init = init;
    to->plan_mutable = mut;
    to->plan_from_schema = from->abi.state_schema_id;
    to->plan_from_fields = from->abi.field_count;
    return ATTO_DEPLOY_OK;
}

/* AttoActorStateMigrateV1 over a derived plan: pure, bounded, no I/O. */
static int derived_migrate(void* context, const int64_t* old_fields, uint64_t old_count,
                           int64_t* new_fields, uint64_t new_count) {
    const AttoActorImageV1* to = (const AttoActorImageV1*)context;
    if (!to || !to->plan_src || old_count != to->plan_from_fields || new_count != to->fields[0])
        return 1;
    for (uint64_t j = 0; j < new_count; ++j)
        new_fields[j] = to->plan_src[j] >= 0 ? old_fields[to->plan_src[j]] : to->plan_init[j];
    return 0;
}

static AttoDeployStatusV1 stage_locked(AttoActorCohortV1* c, AttoActorImageV1* candidate) {
    AttoDeployStatusV1 st = ATTO_DEPLOY_OK;
    int migrates = 0, returns = 0;
    if (c->candidate) st = ATTO_DEPLOY_BUSY;
    else if (candidate == c->stable || !seam_compatible(c->stable, candidate)) st = ATTO_DEPLOY_INCOMPATIBLE;
    else if (!code_only(c->stable, candidate)) {
        WrittenMigration written;
        if (!find_written(c->stable, candidate, &written)) st = derive_plan(c->stable, candidate);
        migrates = 1;
        returns = find_written(candidate, c->stable, &written);
    }
    if (st == ATTO_DEPLOY_OK) {
        c->candidate = candidate;
        c->candidate_migrates = migrates;
        c->candidate_returns = returns;
        memset(&c->canary, 0, sizeof c->canary);   /* new candidate, no fence or history */
        image_ref(candidate);
    }
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_stage_v1(AttoActorCohortV1* c, AttoActorImageV1* candidate) {
    if (!c || !candidate) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = stage_locked(c, candidate);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

static AttoDeployStatusV1 publish_status(int rc) {
    switch (rc) {
        case ATTO_ACTOR_CODE_OK: return ATTO_DEPLOY_OK;
        case ATTO_ACTOR_CODE_SHAPE_MISMATCH: return ATTO_DEPLOY_INCOMPATIBLE;
        case ATTO_ACTOR_CODE_MIGRATION_PENDING:
        case ATTO_ACTOR_CODE_MIGRATION_FAILED: return ATTO_DEPLOY_BUSY; /* failed just now: retry */
        default: return ATTO_DEPLOY_BAD_MEMBER;
    }
}

/* Publish `image` to member m. Caller holds the cohort mutex. `from` is the
 * image the member's latest published route runs (its heap layout). */
static AttoDeployStatusV1 route_member(Member* m, AttoActorImageV1* from,
                                       AttoActorImageV1* image, int to_candidate, int migrate,
                                       uint64_t budget) {
    AttoActorCodeEvidenceV1 e;
    if (atto_source_actor_code_evidence_v1(m->actor, &e) && e.route_failure && e.adopted != m->generation) {
        /* Its last migration failed, so it still runs what it ran before. It
         * can only return there, and there is nothing to migrate back. */
        if (image->abi.state_schema_id != m->before_schema) return ATTO_DEPLOY_INCOMPATIBLE;
        (void)atto_source_actor_settle_failed_migration_v1(m->actor);
        migrate = 0;
    }
    ImageLease* lease = image_lease_new(image);
    if (!lease) return ATTO_DEPLOY_RESOURCE_LIMIT;
    WrittenMigration* const written = &lease->written;
    if (migrate && find_written(from, image, written))
        atomic_fetch_add_explicit(&written->code->leases, 1, memory_order_acq_rel);
    uint64_t next = 0;
    const int rc = migrate
        ? atto_source_actor_publish_migration_budgeted_v1(
              m->actor, image->on_message, from->abi.slot_capacity, from->abi.field_count,
              image->abi.slot_capacity, image->abi.field_count,
              written->run ? written->mutable_fields : image->plan_mutable,
              written->run ? written_migrate : derived_migrate,
              written->run ? (void*)written : (void*)image, budget,
              &lease->base, m->generation, &next)
        : atto_source_actor_publish_code_v1(
              m->actor, image->on_message, image->abi.slot_capacity, &lease->base,
              m->generation, &next);
    if (rc != ATTO_ACTOR_CODE_OK) image_lease_release(&lease->base);
    if (rc == ATTO_ACTOR_CODE_BAD_ACTOR) {
        /* Crashed, stopping or gone: it will never run another turn, so there
         * is nothing to publish. Only its assignment changes, and that is what
         * its supervised restart uses. It must not fail the whole change: a
         * crashed canary is exactly when the others have to roll back. */
        m->on_candidate = to_candidate;
        reset_evidence(m);
        m->fault_counted = 1;        /* the new image never ran here */
        m->only_reassigned = 1;
        return ATTO_DEPLOY_OK;
    }
    if (rc != ATTO_ACTOR_CODE_OK) return publish_status(rc);
    if (migrate) m->before_schema = from->abi.state_schema_id;
    reset_evidence(m);
    m->only_reassigned = 0;
    m->generation = next;
    m->on_candidate = to_candidate;
    m->failed_baseline = failed_count(m->actor);
    return ATTO_DEPLOY_OK;
}

static AttoDeployStatusV1 set_traffic_locked(
        AttoActorCohortV1* c, uint32_t bps, uint64_t expected_epoch, AttoDeployRoutingReceiptV1* out) {
    AttoDeployStatusV1 st = ATTO_DEPLOY_OK;
    size_t to_cand = 0, to_stable = 0, applied = 0;
    if (expected_epoch != c->epoch) st = ATTO_DEPLOY_STALE_EPOCH;
    else if (bps && !c->candidate) st = ATTO_DEPLOY_NO_CANDIDATE;
    else if (c->epoch == UINT64_MAX) st = ATTO_DEPLOY_RESOURCE_LIMIT;
    else if (c->candidate_migrates && !c->candidate_returns
             && ((bps != 0 && bps != ATTO_DEPLOY_BPS_TOTAL) || c->candidate_bps > bps))
        /* No `downgrade to`: no partial canary, and a migrated member can
         * never be routed back to the old schema (#662 s5). */
        st = ATTO_DEPLOY_ROLLBACK_UNAVAILABLE;
    size_t i = 0;
    for (; st == ATTO_DEPLOY_OK && i < c->size; ++i) {
        Member* m = &c->members[i];
        const int want = m->bucket < bps;
        if (want == m->on_candidate) continue;
        st = route_member(m, want ? c->stable : c->candidate, want ? c->candidate : c->stable,
                          want, c->candidate_migrates, c->migration_budget);
        if (st == ATTO_DEPLOY_OK) { ++applied; if (want) ++to_cand; else ++to_stable; }
    }
    if (st != ATTO_DEPLOY_OK && applied && !c->candidate_migrates && bps > c->candidate_bps) {
        /* A failed INCREASE is undone. A failed decrease is not: members
         * already back on stable stay there and the caller retries.
         * A migrating rollout is not undone here: its members migrate on their
         * next turn. The receipt reports it, and set_traffic can be retried. */
        for (size_t j = 0; j < i; ++j) {
            Member* m = &c->members[j];
            const int had = m->bucket < c->candidate_bps;
            if (had != m->on_candidate)
                (void)route_member(m, had ? c->stable : c->candidate,
                                   had ? c->candidate : c->stable, had, 0, UINT64_MAX);
        }
    }
    if (st == ATTO_DEPLOY_OK) { c->candidate_bps = bps; c->epoch++; }
    if (out) {
        size_t on = 0;
        for (size_t j = 0; j < c->size; ++j) on += c->members[j].on_candidate != 0;
        *out = (AttoDeployRoutingReceiptV1){c->epoch, c->candidate_bps, c->size, on,
            st == ATTO_DEPLOY_OK ? to_cand : 0, st == ATTO_DEPLOY_OK ? to_stable : 0};
    }
    return st;
}

/* While a controller runs, it alone changes routing. */
static int canary_owns_routing(const AttoActorCohortV1* c) {
    return c->canary.phase == ATTO_CANARY_RUNNING || c->canary.phase == ATTO_CANARY_ROLLING_BACK;
}

AttoDeployStatusV1 atto_actor_cohort_set_traffic_v1(
        AttoActorCohortV1* c, uint32_t bps, uint64_t expected_epoch, AttoDeployRoutingReceiptV1* out) {
    if (!c || bps > ATTO_DEPLOY_BPS_TOTAL) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = canary_owns_routing(c)
        ? ATTO_DEPLOY_BUSY : set_traffic_locked(c, bps, expected_epoch, out);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

static AttoDeployStatusV1 promote_locked(AttoActorCohortV1* c, uint64_t expected, uint64_t* out_epoch) {
    AttoDeployStatusV1 st = ATTO_DEPLOY_OK;
    if (expected != c->epoch) st = ATTO_DEPLOY_STALE_EPOCH;
    else if (!c->candidate) st = ATTO_DEPLOY_NO_CANDIDATE;
    else if (c->candidate_bps != ATTO_DEPLOY_BPS_TOTAL) st = ATTO_DEPLOY_BUSY;
    if (st == ATTO_DEPLOY_OK) {
        image_unref(c->stable);
        c->stable = c->candidate;           /* keeps the candidate's cohort ref */
        c->candidate = NULL;
        c->candidate_bps = 0;
        c->candidate_migrates = c->candidate_returns = 0;
        for (size_t i = 0; i < c->size; ++i) c->members[i].on_candidate = 0;
        c->epoch++;
    }
    if (out_epoch) *out_epoch = c->epoch;
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_promote_v1(AttoActorCohortV1* c, uint64_t expected, uint64_t* out_epoch) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = canary_owns_routing(c)
        ? ATTO_DEPLOY_BUSY : promote_locked(c, expected, out_epoch);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

static AttoDeployStatusV1 abort_locked(AttoActorCohortV1* c, uint64_t expected, uint64_t* out_epoch) {
    AttoDeployStatusV1 st = ATTO_DEPLOY_OK;
    if (expected != c->epoch) st = ATTO_DEPLOY_STALE_EPOCH;
    else if (!c->candidate) st = ATTO_DEPLOY_NO_CANDIDATE;
    else if (c->candidate_bps != 0) st = ATTO_DEPLOY_BUSY;
    if (st == ATTO_DEPLOY_OK) { image_unref(c->candidate); c->candidate = NULL; c->candidate_migrates = c->candidate_returns = 0; c->epoch++; }
    if (out_epoch) *out_epoch = c->epoch;
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_abort_v1(AttoActorCohortV1* c, uint64_t expected, uint64_t* out_epoch) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = canary_owns_routing(c)
        ? ATTO_DEPLOY_BUSY : abort_locked(c, expected, out_epoch);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_health_v1(
        AttoActorCohortV1* c, AttoDeployHealthV1 predicate, void* ctx, AttoDeployHealthReportV1* out) {
    if (!c || !out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    *out = (AttoDeployHealthReportV1){0};
    pthread_mutex_lock(&c->mutex);
    for (size_t i = 0; i < c->size; ++i) {
        const Member* m = &c->members[i];
        OresSourceActorMessageReceipt r;
        int healthy = oreslang_source_actor_message_receipt_id(m->actor, &r)
            && r.failed_messages == m->failed_baseline
            && atto_source_actor_route_failure_v1(m->actor) == 0
            && (!predicate || predicate(m->actor, &r, ctx));
        if (m->on_candidate) { out->candidate_members++; out->candidate_unhealthy += !healthy; }
        else { out->stable_members++; out->stable_unhealthy += !healthy; }
    }
    pthread_mutex_unlock(&c->mutex);
    return ATTO_DEPLOY_OK;
}

size_t atto_actor_cohort_size_v1(const AttoActorCohortV1* c) {
    if (!c) return 0;
    pthread_mutex_lock((pthread_mutex_t*)&c->mutex);
    const size_t n = c->size;
    pthread_mutex_unlock((pthread_mutex_t*)&c->mutex);
    return n;
}

AttoDeployStatusV1 atto_actor_cohort_member_v1(AttoActorCohortV1* c, size_t index, AttoDeployMemberV1* out) {
    if (!c || !out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    AttoDeployStatusV1 st = index < c->size ? ATTO_DEPLOY_OK : ATTO_DEPLOY_INVALID_ARGUMENT;
    if (st == ATTO_DEPLOY_OK) {
        const Member* m = &c->members[index];
        *out = (AttoDeployMemberV1){m->actor, m->key, m->bucket, m->on_candidate, m->generation};
    }
    pthread_mutex_unlock(&c->mutex);
    return st;
}

uint64_t atto_actor_cohort_epoch_v1(AttoActorCohortV1* c) {
    if (!c) return 0;
    pthread_mutex_lock(&c->mutex);
    const uint64_t e = c->epoch;
    pthread_mutex_unlock(&c->mutex);
    return e;
}

void atto_actor_cohort_close_v1(AttoActorCohortV1* c) {
    if (!c) return;
    if (c->candidate) image_unref(c->candidate);
    image_unref(c->stable);
    pthread_mutex_destroy(&c->mutex);
    free(c);
}

void atto_deploy_heap_digest_v1(uint64_t schema_fingerprint, const int64_t* fields,
                                uint32_t field_count, uint8_t out[32]) {
    static const char prefix[] = "atto-cbc21-heap-digest:v1"; /* + the NUL below */
    Sha256 s; sha256_init(&s);
    sha256_update(&s, (const uint8_t*)prefix, sizeof prefix);   /* includes '\0' */
    uint8_t w[8];
    for (int i = 0; i < 8; ++i) w[i] = (uint8_t)(schema_fingerprint >> (8 * i));
    sha256_update(&s, w, 8);
    for (int i = 0; i < 4; ++i) w[i] = (uint8_t)(field_count >> (8 * i));
    sha256_update(&s, w, 4);
    for (uint32_t f = 0; f < field_count; ++f) {
        const uint64_t v = (uint64_t)fields[f];
        for (int i = 0; i < 8; ++i) w[i] = (uint8_t)(v >> (8 * i));
        sha256_update(&s, w, 8);
    }
    sha256_final(&s, out);
}

AttoDeployStatusV1 atto_actor_cohort_set_migration_budget_v1(AttoActorCohortV1* c, uint64_t bytes) {
    if (!c || bytes == 0) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    c->migration_budget = bytes;
    pthread_mutex_unlock(&c->mutex);
    return ATTO_DEPLOY_OK;
}

/* ---- automatic canary controller --------------------------------------- */

static int64_t clamp_i64(uint64_t v) { return v > INT64_MAX ? INT64_MAX : (int64_t)v; }

/* The host health check sees only candidate members that have completed a turn
 * on the candidate: an older reply says nothing about the new image. */
static int policy_unhealthy(const AttoActorCohortV1* c, const Member* m, const AttoActorCodeEvidenceV1* e) {
    OresSourceActorMessageReceipt r;
    return c->canary.policy.healthy && e->adopted == m->generation && e->succeeded
        && oreslang_source_actor_message_receipt_id(m->actor, &r)
        && !c->canary.policy.healthy(m->actor, &r, c->canary.policy.context);
}

/* Fold new candidate evidence into the rollout totals. Returns how many
 * candidate members have not adopted the candidate yet. */
static size_t collect_evidence(AttoActorCohortV1* c, size_t* members) {
    size_t unadopted = 0;
    *members = 0;
    for (size_t i = 0; i < c->size; ++i) {
        Member* m = &c->members[i];
        if (!m->on_candidate) continue;
        ++*members;
        if (m->only_reassigned) continue;   /* its counters belong to the old image */
        AttoActorCodeEvidenceV1 e;
        if (!atto_source_actor_code_evidence_v1(m->actor, &e)) {
            if (!m->fault_counted) { c->canary.failures++; m->fault_counted = 1; }
            continue;
        }
        if (e.adopted != m->generation) ++unadopted;
        else {
            c->canary.samples += e.succeeded - m->seen_ok;
            m->seen_ok = e.succeeded;
            if (e.failed != m->seen_failed) {
                c->canary.failures += e.failed - m->seen_failed;
                m->seen_failed = e.failed;
                m->fault_counted = 1;
            }
        }
        if (!m->fault_counted && (e.route_failure || policy_unhealthy(c, m, &e))) {
            c->canary.failures++;
            m->fault_counted = 1;
        }
    }
    return unadopted;
}

static void canary_report(const AttoActorCohortV1* c, AttoCanaryReportV1* out) {
    if (!out) return;
    size_t on = 0;
    for (size_t i = 0; i < c->size; ++i) on += c->members[i].on_candidate != 0;
    *out = (AttoCanaryReportV1){c->canary.phase, c->canary.step, c->candidate_bps, on,
        c->canary.samples, c->canary.failures, c->canary.fenced, c->epoch,
        c->canary.phase == ATTO_CANARY_RUNNING && c->canary.waiting};
}

static AttoDeployStatusV1 canary_start_locked(
        AttoActorCohortV1* c, const AttoCanaryPolicyV1* p, uint64_t now, uint64_t expected_epoch) {
    if (p->step_count < 1 || p->step_count > ATTO_CANARY_MAX_STEPS
        || p->min_samples < 1 || p->max_ticks < 1 || p->steps_bps[p->step_count - 1] != ATTO_DEPLOY_BPS_TOTAL)
        return ATTO_DEPLOY_INVALID_ARGUMENT;
    for (uint32_t i = 0; i < p->step_count; ++i)
        if (p->steps_bps[i] <= (i ? p->steps_bps[i - 1] : 0)) return ATTO_DEPLOY_INVALID_ARGUMENT;
    AttoDeployStatusV1 st = ATTO_DEPLOY_OK;
    if (canary_owns_routing(c)) st = ATTO_DEPLOY_BUSY;
    else if (expected_epoch != c->epoch) st = ATTO_DEPLOY_STALE_EPOCH;
    else if (!c->candidate) st = ATTO_DEPLOY_NO_CANDIDATE;
    else if (c->candidate_bps) st = ATTO_DEPLOY_BUSY;
    else st = set_traffic_locked(c, p->steps_bps[0], expected_epoch, NULL);
    if (st == ATTO_DEPLOY_OK) {
        memset(&c->canary, 0, sizeof c->canary);
        c->canary.phase = ATTO_CANARY_RUNNING;
        c->canary.policy = *p;
        c->canary.step_start = c->canary.last_tick = now;
    }
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_canary_start_v1(
        AttoActorCohortV1* c, const AttoCanaryPolicyV1* p, uint64_t now,
        uint64_t expected_epoch, AttoCanaryReportV1* out) {
    if (!c || !p) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = canary_start_locked(c, p, now, expected_epoch);
    if (st != ATTO_DEPLOY_INVALID_ARGUMENT) canary_report(c, out);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

static AttoDeployStatusV1 canary_roll_back(AttoActorCohortV1* c) {
    c->canary.fenced = 1;                    /* before any routing change */
    if (c->candidate_migrates && !c->candidate_returns) {
        c->canary.phase = ATTO_CANARY_HALTED;
        return ATTO_DEPLOY_ROLLBACK_UNAVAILABLE;
    }
    c->canary.phase = ATTO_CANARY_ROLLING_BACK;
    AttoDeployStatusV1 st = c->candidate_bps ? set_traffic_locked(c, 0, c->epoch, NULL) : ATTO_DEPLOY_OK;
    if (st == ATTO_DEPLOY_OK) st = abort_locked(c, c->epoch, NULL);
    if (st == ATTO_DEPLOY_OK) c->canary.phase = ATTO_CANARY_ROLLED_BACK;
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_canary_tick_v1(
        AttoActorCohortV1* c, uint64_t now, AttoCanaryReportV1* out) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    AttoDeployStatusV1 st = ATTO_DEPLOY_OK;
    if (c->canary.phase == ATTO_CANARY_IDLE) st = ATTO_DEPLOY_NO_CANDIDATE;
    else if (now < c->canary.last_tick) st = ATTO_DEPLOY_INVALID_ARGUMENT;
    else if (c->canary.phase == ATTO_CANARY_ROLLING_BACK) st = canary_roll_back(c);
    else if (c->canary.phase == ATTO_CANARY_RUNNING) {
        const AttoCanaryPolicyV1* p = &c->canary.policy;
        c->canary.last_tick = now;
        size_t members = 0;
        const size_t unadopted = collect_evidence(c, &members);
        /* A schema change is final once promoted, so every member must have
         * migrated first; until then its evidence is incomplete. */
        const uint64_t samples = c->candidate_migrates && unadopted ? 0 : c->canary.samples;
        const int64_t elapsed = clamp_i64(now - c->canary.step_start), deadline = clamp_i64(p->max_ticks);
        AttoCanaryActionV1 action = atto_canary_decide_v1((int64_t)members, clamp_i64(c->canary.failures),
            clamp_i64(p->max_failures), clamp_i64(samples), clamp_i64(p->min_samples), elapsed, deadline);
        if (p->held) {
            c->canary.waiting = action == ATTO_CANARY_ADVANCE;
            action = atto_canary_held_decide_v1(action, c->canary.released, elapsed, deadline);
        }
        switch (action) {
            case ATTO_CANARY_HOLD: break;
            case ATTO_CANARY_ROLLBACK: st = canary_roll_back(c); break;
            case ATTO_CANARY_ADVANCE:
                if (c->canary.step + 1 == p->step_count) {
                    st = promote_locked(c, c->epoch, NULL);
                    if (st == ATTO_DEPLOY_OK) c->canary.phase = ATTO_CANARY_PROMOTED;
                } else {
                    st = set_traffic_locked(c, p->steps_bps[c->canary.step + 1], c->epoch, NULL);
                    if (st == ATTO_DEPLOY_OK) {
                        c->canary.step++;
                        c->canary.step_start = now;
                        c->canary.samples = 0;
                        c->canary.waiting = c->canary.released = 0;
                    }
                }
                break;
        }
    }
    canary_report(c, out);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

static AttoDeployStatusV1 canary_continue_locked(AttoActorCohortV1* c, uint64_t expected_epoch) {
    if (c->canary.phase != ATTO_CANARY_RUNNING) return ATTO_DEPLOY_NO_CANDIDATE;
    if (expected_epoch != c->epoch) return ATTO_DEPLOY_STALE_EPOCH;
    if (!c->canary.waiting) return ATTO_DEPLOY_BUSY;
    c->canary.released = 1;
    return ATTO_DEPLOY_OK;
}

AttoDeployStatusV1 atto_actor_cohort_canary_continue_v1(
        AttoActorCohortV1* c, uint64_t expected_epoch, AttoCanaryReportV1* out) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = canary_continue_locked(c, expected_epoch);
    canary_report(c, out);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

static AttoDeployStatusV1 canary_cancel_locked(AttoActorCohortV1* c) {
    return canary_owns_routing(c) ? canary_roll_back(c) : ATTO_DEPLOY_NO_CANDIDATE;
}

AttoDeployStatusV1 atto_actor_cohort_canary_cancel_v1(AttoActorCohortV1* c, AttoCanaryReportV1* out) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = canary_cancel_locked(c);
    canary_report(c, out);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_try_send_v1(
        AttoActorCohortV1* c, size_t index, int64_t payload, AttoDeployMemberV1* out) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    AttoDeployStatusV1 st = ATTO_DEPLOY_INVALID_ARGUMENT;
    if (index < c->size) {
        Member* m = &c->members[index];
        AttoActorCodeEvidenceV1 e;
        const int live = atto_source_actor_code_evidence_v1(m->actor, &e) && !e.stopped;
        const int faulty = m->on_candidate && (!live || m->fault_counted || e.route_failure
            || (e.adopted == m->generation && e.failed) || policy_unhealthy(c, m, &e));
        /* Zero tolerance: one bad member fences the candidate at once instead
         * of at the next tick. The tick still counts it and rolls back. */
        if (faulty && c->canary.phase == ATTO_CANARY_RUNNING && c->canary.policy.max_failures == 0)
            c->canary.fenced = 1;
        if (!live || (m->on_candidate && (c->canary.fenced || faulty))) st = ATTO_DEPLOY_NO_ELIGIBLE_ROUTE;
        else st = oreslang_source_actor_try_send_id(m->actor, payload) ? ATTO_DEPLOY_OK : ATTO_DEPLOY_BUSY;
        if (out) *out = (AttoDeployMemberV1){m->actor, m->key, m->bucket, m->on_candidate, m->generation};
    }
    pthread_mutex_unlock(&c->mutex);
    return st;
}

/* ---- operation receipts ------------------------------------------------- */

/* Same rules as atto-common-source stdlib/core/deploy_receipt.atto. */
AttoReceiptAdmitV1 atto_receipt_admit_v1(int same_namespace, int64_t sequence, int64_t issued,
                                         int64_t high, int retained, int same_request) {
    if (!same_namespace) return ATTO_RECEIPT_UNKNOWN;
    if (sequence < 1 || sequence > issued) return ATTO_RECEIPT_INVALID;
    if (retained) return same_request ? ATTO_RECEIPT_REPLAY : ATTO_RECEIPT_CONFLICT;
    return sequence <= high ? ATTO_RECEIPT_EXPIRED : ATTO_RECEIPT_RUN;
}
int64_t atto_receipt_issue_v1(int64_t issued) { return issued < 0 || issued == INT64_MAX ? 0 : issued + 1; }
int64_t atto_receipt_slot_v1(int64_t sequence, int64_t capacity) {
    return sequence < 1 || capacity < 1 ? -1 : sequence % capacity;
}

/* Keep only what the kind uses, so ignored fields never cause a conflict. */
static int canonical_request(const AttoDeployRequestV1* in, AttoDeployRequestV1* out) {
    *out = (AttoDeployRequestV1){.kind = in->kind, .expected_epoch = in->expected_epoch};
    switch (in->kind) {
        case ATTO_DEPLOY_OP_STAGE:
            out->candidate = in->candidate;
            out->candidate_id = in->candidate_id;
            out->key_argument = in->key_argument;
            return 1;
        case ATTO_DEPLOY_OP_SET_TRAFFIC: out->candidate_bps = in->candidate_bps; return 1;
        case ATTO_DEPLOY_OP_PROMOTE:
        case ATTO_DEPLOY_OP_ABORT:
        case ATTO_DEPLOY_OP_CANARY_CONTINUE: return 1;
        case ATTO_DEPLOY_OP_CANARY_START:
            out->policy = in->policy;
            for (uint32_t i = in->policy.step_count; i < ATTO_CANARY_MAX_STEPS; ++i) out->policy.steps_bps[i] = 0;
            out->now = in->now;
            return 1;
        case ATTO_DEPLOY_OP_CANARY_CANCEL: out->expected_epoch = 0; return 1;
    }
    return 0;
}

/* Field by field: the structs have padding. */
static int same_request(const AttoDeployRequestV1* a, const AttoDeployRequestV1* b) {
    const AttoCanaryPolicyV1 *p = &a->policy, *q = &b->policy;
    return a->kind == b->kind && a->expected_epoch == b->expected_epoch
        && a->candidate == b->candidate && a->candidate_id == b->candidate_id && a->key_argument == b->key_argument
        && a->candidate_bps == b->candidate_bps && a->now == b->now
        && memcmp(p->steps_bps, q->steps_bps, sizeof p->steps_bps) == 0
        && p->step_count == q->step_count && p->min_samples == q->min_samples
        && p->max_ticks == q->max_ticks && p->max_failures == q->max_failures
        && p->healthy == q->healthy && p->context == q->context && p->held == q->held;
}

static AttoReceiptAdmitV1 look_up(const AttoDeployReceiptsV1* r, AttoDeployOperationIdV1 id,
                                  const AttoDeployRequestV1* request, int64_t* slot) {
    const int64_t sequence = clamp_i64(id.sequence);
    *slot = atto_receipt_slot_v1(sequence, ATTO_DEPLOY_RECEIPT_CAPACITY);
    const int retained = *slot >= 0 && r->kept[*slot].receipt.operation.sequence == id.sequence;
    return atto_receipt_admit_v1(id.namespace_id == r->namespace_id, sequence, r->issued, r->high, retained,
        retained && (!request || same_request(request, &r->kept[*slot].request)));
}

static AttoDeployStatusV1 refused(AttoReceiptAdmitV1 a) {
    return a == ATTO_RECEIPT_CONFLICT ? ATTO_DEPLOY_OPERATION_CONFLICT
         : a == ATTO_RECEIPT_EXPIRED ? ATTO_DEPLOY_RECEIPT_EXPIRED
         : a == ATTO_RECEIPT_UNKNOWN ? ATTO_DEPLOY_OUTCOME_UNKNOWN : ATTO_DEPLOY_INVALID_ARGUMENT;
}

AttoDeployStatusV1 atto_deploy_receipts_open_v1(AttoDeployReceiptsV1* r) {
    if (!r) return ATTO_DEPLOY_INVALID_ARGUMENT;
    memset(r, 0, sizeof *r);
    return getentropy(&r->namespace_id, sizeof r->namespace_id) == 0 && r->namespace_id
        ? ATTO_DEPLOY_OK : ATTO_DEPLOY_RESOURCE_LIMIT;
}

AttoDeployStatusV1 atto_deploy_receipts_issue_v1(AttoDeployReceiptsV1* r, AttoDeployOperationIdV1* out) {
    if (!r || !out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    const int64_t next = atto_receipt_issue_v1(r->issued);
    if (next) r->issued = next;
    *out = (AttoDeployOperationIdV1){r->namespace_id, (uint64_t)next};
    return next ? ATTO_DEPLOY_OK : ATTO_DEPLOY_RESOURCE_LIMIT;
}

AttoDeployStatusV1 atto_deploy_receipts_submit_v1(
        AttoDeployReceiptsV1* r, AttoDeployOperationIdV1 id, const AttoDeployRequestV1* request,
        AttoDeployRunV1 run, void* target, AttoDeployOperationReceiptV1* out) {
    AttoDeployOperationReceiptV1 receipt = {0};
    AttoDeployRequestV1 wanted;
    if (out) *out = receipt;
    if (!r || !run || !request || !canonical_request(request, &wanted)) return ATTO_DEPLOY_INVALID_ARGUMENT;
    int64_t slot;
    const AttoReceiptAdmitV1 admit = look_up(r, id, &wanted, &slot);
    AttoDeployStatusV1 st;
    if (admit == ATTO_RECEIPT_RUN) {
        receipt.operation = id;
        receipt.kind = wanted.kind;
        st = receipt.status = run(target, &wanted, &receipt.routing);
        r->high = (int64_t)id.sequence;
        r->kept[slot].request = wanted;
        r->kept[slot].receipt = receipt;
    } else if (admit == ATTO_RECEIPT_REPLAY) {
        receipt = r->kept[slot].receipt;
        receipt.replayed = 1;
        st = receipt.status;
    } else {
        st = refused(admit);
    }
    if (out) *out = receipt;
    return st;
}

AttoDeployStatusV1 atto_deploy_receipts_status_v1(
        const AttoDeployReceiptsV1* r, AttoDeployOperationIdV1 id, AttoDeployOperationReceiptV1* out) {
    if (!r || !out) return ATTO_DEPLOY_INVALID_ARGUMENT;
    memset(out, 0, sizeof *out);
    int64_t slot;
    const AttoReceiptAdmitV1 admit = look_up(r, id, NULL, &slot);
    if (admit != ATTO_RECEIPT_REPLAY) return admit == ATTO_RECEIPT_RUN ? ATTO_DEPLOY_OUTCOME_UNKNOWN : refused(admit);
    *out = r->kept[slot].receipt;
    out->replayed = 1;
    return ATTO_DEPLOY_OK;
}

static AttoDeployStatusV1 run_locked(AttoActorCohortV1* c, const AttoDeployRequestV1* q,
                                     AttoDeployRoutingReceiptV1* routing) {
    /* These check who owns routing themselves. */
    if (q->kind == ATTO_DEPLOY_OP_CANARY_CANCEL) return canary_cancel_locked(c);
    if (q->kind == ATTO_DEPLOY_OP_CANARY_CONTINUE) return canary_continue_locked(c, q->expected_epoch);
    if (q->kind == ATTO_DEPLOY_OP_CANARY_START)
        return canary_start_locked(c, &q->policy, q->now, q->expected_epoch);
    if (canary_owns_routing(c)) return ATTO_DEPLOY_BUSY;
    switch (q->kind) {
        case ATTO_DEPLOY_OP_STAGE:
            if (!q->candidate || q->candidate->id != q->candidate_id || q->key_argument) return ATTO_DEPLOY_INVALID_ARGUMENT;
            return q->expected_epoch != c->epoch ? ATTO_DEPLOY_STALE_EPOCH : stage_locked(c, q->candidate);
        case ATTO_DEPLOY_OP_SET_TRAFFIC:
            return q->candidate_bps > ATTO_DEPLOY_BPS_TOTAL ? ATTO_DEPLOY_INVALID_ARGUMENT
                : set_traffic_locked(c, q->candidate_bps, q->expected_epoch, routing);
        case ATTO_DEPLOY_OP_PROMOTE: return promote_locked(c, q->expected_epoch, NULL);
        default: return abort_locked(c, q->expected_epoch, NULL);
    }
}

static AttoDeployStatusV1 run_request(void* cohort, const AttoDeployRequestV1* q, AttoDeployRoutingReceiptV1* routing) {
    AttoActorCohortV1* c = cohort;
    const AttoDeployStatusV1 st = run_locked(c, q, routing);
    routing->routing_epoch = c->epoch;
    routing->candidate_bps = c->candidate_bps;
    routing->members = c->size;
    routing->on_candidate = 0;
    for (size_t i = 0; i < c->size; ++i) routing->on_candidate += c->members[i].on_candidate != 0;
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_operation_issue_v1(AttoActorCohortV1* c, AttoDeployOperationIdV1* out) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = atto_deploy_receipts_issue_v1(&c->operations, out);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_operation_submit_v1(
        AttoActorCohortV1* c, AttoDeployOperationIdV1 id, const AttoDeployRequestV1* request,
        AttoDeployOperationReceiptV1* out) {
    if (out) memset(out, 0, sizeof *out);
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = atto_deploy_receipts_submit_v1(&c->operations, id, request, run_request, c, out);
    pthread_mutex_unlock(&c->mutex);
    return st;
}

AttoDeployStatusV1 atto_actor_cohort_operation_status_v1(
        AttoActorCohortV1* c, AttoDeployOperationIdV1 id, AttoDeployOperationReceiptV1* out) {
    if (!c) return ATTO_DEPLOY_INVALID_ARGUMENT;
    pthread_mutex_lock(&c->mutex);
    const AttoDeployStatusV1 st = atto_deploy_receipts_status_v1(&c->operations, id, out);
    pthread_mutex_unlock(&c->mutex);
    return st;
}
