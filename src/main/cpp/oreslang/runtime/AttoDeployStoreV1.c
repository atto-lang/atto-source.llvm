/* See AttoDeployStoreV1.h. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "oreslang/runtime/AttoDeployStoreV1.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define HEADER "atto-deploy-record/1"
#define INCOMING ATTO_DEPLOY_STORE_INCOMING
#define NEW_RECORD "+record"
#define RECORD_MAX_BYTES 1024
#define IMAGE_MAX_BYTES (INT64_C(256) << 20)   /* the image loader's limit */

void atto_deploy_hex_v1(const uint8_t sha[32], char out[65]) {
    for (int i = 0; i < 32; ++i) snprintf(out + 2 * i, 3, "%02x", sha[i]);
}

int atto_deploy_unhex_v1(const char* s, uint8_t out[32]) {
    if (strlen(s) != 64) return 0;
    for (int i = 0; i < 64; ++i) {
        const char ch = s[i];
        const int v = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
        if (v < 0) return 0;
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] | v : v << 4);
    }
    return 1;
}

int atto_deploy_store_open_v1(const char* directory) {
    struct stat s;
    const int dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return -1;
    if (fstat(dir, &s) != 0 || s.st_uid != geteuid() || (s.st_mode & 077) != 0) { close(dir); return -1; }
    if (flock(dir, LOCK_EX | LOCK_NB) != 0) {
        const int held = errno == EWOULDBLOCK;
        close(dir);
        return held ? -2 : -1;
    }
    return dir;
}

static int write_all(int fd, const char* data, size_t size) {
    while (size) {
        const ssize_t n = write(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        data += n;
        size -= (size_t)n;
    }
    return 1;
}

/* On macOS, fsync leaves the data in the disk's own cache. */
static int flush(int fd) {
#ifdef F_FULLFSYNC
    if (fcntl(fd, F_FULLFSYNC) == 0) return 1;   /* not every file system has it */
#endif
    return fsync(fd) == 0;
}

/* Flush and close, then give the file its final name, then flush the name. */
static int publish(int dir, int fd, int ok, const char* from, const char* to) {
    ok = ok && flush(fd);
    ok = close(fd) == 0 && ok;
    ok = ok && (!to || (renameat(dir, from, dir, to) == 0 && flush(dir)));
    if (!ok) unlinkat(dir, from, 0);
    return ok;
}

static void record_name(char out[ATTO_DEPLOY_STORE_NAME], const char* cohort) { snprintf(out, ATTO_DEPLOY_STORE_NAME, "%s.record", cohort); }

void atto_deploy_store_tried_v1(char out[ATTO_DEPLOY_STORE_NAME], const char* cohort, const uint8_t sha[32]) {
    char hex[65];
    atto_deploy_hex_v1(sha, hex);
    snprintf(out, ATTO_DEPLOY_STORE_NAME, "%s+%s", cohort, hex);
}

static int record_text(const AttoDeployRecordV1* r, char out[RECORD_MAX_BYTES]) {
    char sha[65], by[96] = "";
    atto_deploy_hex_v1(r->sha, sha);
    if (r->by.sequence)
        snprintf(by, sizeof by, "operation\t%" PRIu64 ":%" PRIu64 "\t%s\t%" PRIu64 "\n",
                 r->by.namespace_id, r->by.sequence, r->by.kind, r->by.expected_epoch);
    return snprintf(out, RECORD_MAX_BYTES, HEADER "\nbase\t%s\ntype\t%s\nimage\t%s\nstarts\t%" PRIu64 "\n%s%s%s%send\n",
                    r->base, r->type, sha, r->starts, r->signature[0] ? "signature\t" : "", r->signature, r->signature[0] ? "\n" : "", by);
}

int atto_deploy_store_read_v1(int dir, const char* cohort, AttoDeployRecordV1* out) {
    char name[ATTO_DEPLOY_STORE_NAME], text[RECORD_MAX_BYTES], sha[65], again[RECORD_MAX_BYTES];
    record_name(name, cohort);
    const int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? 0 : -1;
    size_t used = 0;
    ssize_t n;
    while (used < sizeof text - 1 && ((n = read(fd, text + used, sizeof text - 1 - used)) > 0 || (n < 0 && errno == EINTR)))
        if (n > 0) used += (size_t)n;
    close(fd);
    text[used] = '\0';
    *out = (AttoDeployRecordV1){0};
    int at = 0, more = 0;
    if (sscanf(text, HEADER "\nbase\t%127[^\t\n]\ntype\t%127[^\t\n]\nimage\t%64[0-9a-f]\nstarts\t%" SCNu64 "\n%n",
               out->base, out->type, sha, &out->starts, &at) != 4 || !at || !atto_deploy_unhex_v1(sha, out->sha))
        return -1;
    /* The signature may be missing, and so may the operation. */
    if (sscanf(text + at, "signature\t%128[0-9a-f]\n%n", out->signature, &more) == 1) at += more;
    (void)sscanf(text + at, "operation\t%" SCNu64 ":%" SCNu64 "\t%15[a-z-]\t%" SCNu64,
                 &out->by.namespace_id, &out->by.sequence, out->by.kind, &out->by.expected_epoch);
    if (out->by.sequence && strcmp(out->by.kind, "promote") != 0 && strcmp(out->by.kind, "canary-start") != 0) return -1;
    /* Only the exact bytes that write produces are accepted. */
    (void)record_text(out, again);
    return strcmp(text, again) == 0 && strlen(text) == used ? 1 : -1;
}

int atto_deploy_store_write_v1(int dir, const char* cohort, const AttoDeployRecordV1* r) {
    char name[ATTO_DEPLOY_STORE_NAME], text[RECORD_MAX_BYTES];
    record_name(name, cohort);
    const int n = record_text(r, text);
    const int fd = openat(dir, NEW_RECORD, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    return fd >= 0 && publish(dir, fd, write_all(fd, text, (size_t)n), NEW_RECORD, name);
}

int atto_deploy_store_remove_v1(int dir, const char* cohort) {
    char name[ATTO_DEPLOY_STORE_NAME];
    record_name(name, cohort);
    return (unlinkat(dir, name, 0) == 0 || errno == ENOENT) && flush(dir);
}

int atto_deploy_store_copy_v1(int dir, const char* path) {
    struct stat s;
    const int in = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);   /* never block on a FIFO */
    if (in < 0) return 0;
    if (fstat(in, &s) != 0 || !S_ISREG(s.st_mode) || s.st_size <= 0 || s.st_size > IMAGE_MAX_BYTES) { close(in); return 0; }
    const int out = openat(dir, INCOMING, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    int readable = 1, written = out >= 0;
    char buffer[65536];
    for (off_t left = s.st_size; readable && written && left > 0;) {
        const ssize_t n = read(in, buffer, left < (off_t)sizeof buffer ? (size_t)left : sizeof buffer);
        if (n < 0 && errno == EINTR) continue;
        readable = n > 0;
        written = !readable || write_all(out, buffer, (size_t)n);
        left -= n;
    }
    close(in);
    if (out >= 0) written = publish(dir, out, readable && written, INCOMING, NULL) || !readable;
    return !written ? -1 : readable;
}

int atto_deploy_store_keep_v1(int dir, const uint8_t sha[32]) {
    char name[80];
    atto_deploy_hex_v1(sha, name);
    strcat(name, ".image");
    if (renameat(dir, INCOMING, dir, name) == 0 && flush(dir)) return 1;
    atto_deploy_store_discard_v1(dir);
    return 0;
}

void atto_deploy_store_discard_v1(int dir) { unlinkat(dir, INCOMING, 0); }

static int ends_with(const char* s, const char* end, size_t* stem) {
    const size_t n = strlen(s), m = strlen(end);
    *stem = n > m ? n - m : 0;
    return n > m && strcmp(s + n - m, end) == 0;
}

static DIR* list(int dir) {
    const int copy = openat(dir, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR* d = copy >= 0 ? fdopendir(copy) : NULL;
    if (!d && copy >= 0) close(copy);
    return d;
}

/* An unreadable record might name any image, so it protects all of them. */
static int recorded(int dir, const uint8_t sha[32]) {
    DIR* d = list(dir);
    int found = !d;
    size_t stem;
    for (struct dirent* e; !found && (e = readdir(d));) {
        char cohort[ATTO_DEPLOY_STORE_NAME - sizeof ".record" + 1];
        AttoDeployRecordV1 r;
        if (!ends_with(e->d_name, ".record", &stem) || stem >= sizeof cohort) continue;
        memcpy(cohort, e->d_name, stem);
        cohort[stem] = '\0';
        const int got = atto_deploy_store_read_v1(dir, cohort, &r);
        found = got < 0 || (got == 1 && memcmp(r.sha, sha, 32) == 0);
    }
    if (d) closedir(d);
    return found;
}

size_t atto_deploy_store_list_tried_v1(int dir, const char* cohort, uint8_t (*out)[32], size_t most) {
    DIR* d = list(dir);
    const size_t name = strlen(cohort);
    size_t n = 0, stem;
    for (struct dirent* e; d && n < most && (e = readdir(d));) {
        char hex[65];
        if (!ends_with(e->d_name, ".record", &stem) || stem != name + 65 || memcmp(e->d_name, cohort, name) != 0 || e->d_name[name] != '+') continue;
        memcpy(hex, e->d_name + name + 1, 64);
        hex[64] = '\0';
        n += (size_t)atto_deploy_unhex_v1(hex, out[n]);
    }
    if (d) closedir(d);
    return n;
}

void atto_deploy_store_sweep_v1(int dir, int (*in_use)(void*, const uint8_t[32]), void* context) {
    DIR* d = list(dir);
    if (!d) return;
    size_t stem;
    for (struct dirent* e; (e = readdir(d));) {
        char hex[65];
        uint8_t sha[32];
        if (!ends_with(e->d_name, ".image", &stem) || stem != 64) continue;
        memcpy(hex, e->d_name, 64);
        hex[64] = '\0';
        if (atto_deploy_unhex_v1(hex, sha) && !in_use(context, sha) && !recorded(dir, sha)) unlinkat(dir, e->d_name, 0);
    }
    closedir(d);
}
