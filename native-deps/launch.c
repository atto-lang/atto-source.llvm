#define _GNU_SOURCE
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// The trusted embedding host supplies all argv entries. Never expose this
// executable to a tenant. No guest-selected path, shell or environment.
static int admitted(int argc, char **argv, const char *pkg, const char *symbol,
                    const char *digest, int expected) {
    if (argc != expected || strcmp(argv[1], "regular") || strcmp(argv[2], pkg) ||
        strcmp(argv[3], symbol) || strcmp(argv[4], digest)) return 0;
    for (int i = 5; i <= 8; ++i)
        if (argv[i][0] != '/') return 0;
    return 1;
}

static int invalid_length(const char *length) {
    if (!length[0] || (length[0] == '0' && length[1])) return 1;
    uint32_t count = 0;
    for (const char *p = length; *p; ++p) {
        if (*p < '0' || *p > '9') return 1;
        count = count * 10u + (uint32_t)(*p - '0');
        if (count > 16777216u) return 1;
    }
    return 0;
}

// The outer host must validate the one-shot response frame and exit status.
// Forward stdin and stdout without turning the binary payload into argv.
int atto_native_launch_buffer(int argc, char **argv, const char *pkg,
                              const char *symbol, const char *digest) {
    if (!admitted(argc, argv, pkg, symbol, digest, 11) ||
        argv[9][0] != '/' || invalid_length(argv[10])) return 1;
    char *args[] = {argv[5],argv[6],"--profile","regular","--allow-native",argv[2],
                    argv[4],"--host",argv[7],argv[8],"--native-lock",argv[9],
                    "call-buffer",argv[3],argv[10],NULL};
    char *env[] = {NULL};
    execve(argv[5], args, env);
    return 126;
}

// No native pointer crosses the process boundary. Preserve binary stdin
// through execve. The helper must consume exactly the approved byte count.
int atto_native_launch_bytes(int argc, char **argv, const char *pkg,
                             const char *symbol, const char *digest) {
    if (!admitted(argc, argv, pkg, symbol, digest, 10)) return 1;
    if (invalid_length(argv[9])) return 1;
    char *args[] = {argv[5],argv[6],"--profile","regular","--allow-native",argv[2],
                    argv[4],"--host",argv[7],argv[8],"call-bytes",argv[3],argv[9],NULL};
    char *env[] = {NULL};
    execve(argv[5], args, env);
    return 126;
}

int atto_native_launch(int argc, char **argv, const char *pkg, const char *symbol,
                       const char *digest, int64_t a, int64_t b) {
    if (!admitted(argc, argv, pkg, symbol, digest, 9)) return 1;
    char left[32], right[32];
    snprintf(left, sizeof left, "%" PRId64, a);
    snprintf(right, sizeof right, "%" PRId64, b);
    char *args[] = {argv[5],argv[6],"--profile","regular","--allow-native",argv[2],
                    argv[4],"--host",argv[7],argv[8],"call",argv[3],left,right,NULL};
    char *env[] = {NULL};
    execve(argv[5], args, env);
    return 126;
}

#include "session.h"
