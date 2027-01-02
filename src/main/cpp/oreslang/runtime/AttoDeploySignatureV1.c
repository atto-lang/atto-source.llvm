/* See AttoDeploySignatureV1.h. */
#include "oreslang/runtime/AttoDeploySignatureV1.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "oreslang/runtime/AttoSha256V1.inc"

/* Only P-256, in portable C, and not visible to the images this process loads. */
#define uECC_PLATFORM 0
#ifdef __SIZEOF_INT128__
#define uECC_WORD_SIZE 8
#else
#define uECC_WORD_SIZE 4
#endif
#define uECC_SUPPORTS_secp160r1 0
#define uECC_SUPPORTS_secp192r1 0
#define uECC_SUPPORTS_secp224r1 0
#define uECC_SUPPORTS_secp256k1 0
#define uECC_SUPPORT_COMPRESSED_POINT 0
#pragma GCC visibility push(hidden)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "oreslang/runtime/micro-ecc/uECC.c"
#pragma GCC diagnostic pop
#pragma GCC visibility pop

#define TRUST_FILE_MAX 65536u
#define KEY_START "p256 04"

/* `count` bytes from twice as many lower-case hex digits. */
static int unhex(const char* text, size_t count, uint8_t* out) {
    for (size_t i = 0; i < 2 * count; ++i) {
        const char ch = text[i];
        const int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (v < 0) return 0;
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
    }
    return 1;
}

/* 1: a key. 0: nothing to read here. -1: something else. */
static int read_line(const char* line, size_t size, uint8_t key[64]) {
    const size_t start = sizeof KEY_START - 1, name = start + 128 + 1;
    if (!size || *line == '#') return 0;
    if (size <= name || memcmp(line, KEY_START, start) != 0 || line[name - 1] != ' ' || !unhex(line + start, 64, key)) return -1;
    for (size_t i = name; i < size; ++i) if ((unsigned char)line[i] < ' ' || line[i] == 127) return -1;
    return uECC_valid_public_key(key, uECC_secp256r1()) ? 1 : -1;
}

int atto_deploy_trust_read_v1(const char* path, AttoDeployTrustV1* out, size_t* line) {
    char text[TRUST_FILE_MAX];
    struct stat s;
    size_t used = 0;
    *out = (AttoDeployTrustV1){0};
    *line = 0;
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);   /* never block on a FIFO */
    if (fd < 0) return 0;
    int whole = 0, ok = fstat(fd, &s) == 0 && S_ISREG(s.st_mode) && !(s.st_mode & (S_IWGRP | S_IWOTH));
    while (ok && !whole && used < sizeof text) {
        const ssize_t n = read(fd, text + used, sizeof text - used);
        if (n > 0) used += (size_t)n;
        else if (n == 0) whole = 1;
        else ok = errno == EINTR;
    }
    close(fd);
    if (!ok || !whole) return 0;
    for (const char *at = text, *const end = text + used; at < end;) {
        const char* const stop = memchr(at, '\n', (size_t)(end - at));
        const size_t size = (size_t)((stop ? stop : end) - at);
        uint8_t key[64];
        const int got = read_line(at, size, key);
        ++*line;
        if (got < 0 || (got && out->count == ATTO_DEPLOY_TRUSTED_KEYS_MAX)) { out->count = 0; return 0; }
        if (got) memcpy(out->keys[out->count++], key, sizeof key);
        at += size + 1;
    }
    *line = 0;
    return out->count != 0;
}

int atto_deploy_signed_v1(const AttoDeployTrustV1* trust, const char* cohort, const uint8_t sha256[32], const char* signature) {
    static const char hex[] = "0123456789abcdef", first[] = "atto-actor-image/1\nsha256\t", second[] = "\ncohort\t";
    uint8_t digest[64], hash[32], bytes[64];
    if (strlen(signature) != ATTO_DEPLOY_SIGNATURE_HEX || !unhex(signature, sizeof bytes, bytes)) return 0;
    for (size_t i = 0; i < 64; ++i) digest[i] = (uint8_t)hex[i % 2 ? sha256[i / 2] & 15 : sha256[i / 2] >> 4];
    Sha256 s;
    sha256_init(&s);
    sha256_update(&s, (const uint8_t*)first, sizeof first - 1);
    sha256_update(&s, digest, sizeof digest);
    sha256_update(&s, (const uint8_t*)second, sizeof second - 1);
    sha256_update(&s, (const uint8_t*)cohort, strlen(cohort));
    sha256_update(&s, (const uint8_t*)"\n", 1);
    sha256_final(&s, hash);
    for (size_t i = 0; i < trust->count; ++i)
        if (uECC_verify(trust->keys[i], hash, sizeof hash, bytes, uECC_secp256r1())) return 1;
    return 0;
}
