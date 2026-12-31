/* See AttoImageFileV1.h. The digest and the private copy are the ones of
 * AttoActorDeployV1.c, which can call this once both are on one branch. */
#if defined(__linux__)
#define _GNU_SOURCE   /* memfd_create, file seals */
#else
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE   /* mkdtemp */
#endif
#include "oreslang/runtime/AttoImageFileV1.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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

void *atto_image_open_verified_v1(const char *path, const uint8_t sha256[32]) {
    uint8_t *bytes = NULL, digest[32];
    size_t size = 0;
    if (!path || !sha256 || !read_file(path, &bytes, &size)) return NULL;
    Sha256 sha;
    sha256_init(&sha);
    sha256_update(&sha, bytes, size);
    sha256_final(&sha, digest);
    void *library = memcmp(digest, sha256, sizeof digest) == 0 ? open_copy(bytes, size) : NULL;
    free(bytes);
    return library;
}
