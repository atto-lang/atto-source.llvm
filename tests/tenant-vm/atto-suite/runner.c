/* Reference runner for the compiled .atto suite. README.md has the rules. Plain C, on the C API only. */
#include "oreslang/runtime/TenantVmCApi.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { COLUMNS = 7, MAX_CASES = 64, MAX_MESSAGES = 16, TENANTS = 20 };
typedef struct {
    uint8_t bytes[64];
    uint32_t length;
} Message;
typedef struct {
    char name[64], end[32];
    OresVmCGuest* guest;
    uint32_t kind, deadline_ms;
    int count;
    Message messages[MAX_MESSAGES];
    char answers[MAX_MESSAGES][32];
} Case;
typedef struct {
    const Case* c;
    int number;
} Job;

static OresVmCHost* host;
static atomic_int failures;

static void bad(const char* what, const char* text) {
    fprintf(stderr, "%s: %s\n", what, text);
    exit(2);
}
static int64_t integer(const char* text) {
    char* end;
    const int64_t value = strtoll(text, &end, 10);
    if (!*text || *end) bad("bad number in cases", text);
    return value;
}
static Message message(const char* text) {
    Message m = {{0}, 0};
    if (strncmp(text, "bytes:", 6) == 0) {
        const int64_t length = integer(text + 6);
        if (length < 0 || length > (int64_t)sizeof m.bytes) bad("bad length in cases", text);
        m.length = (uint32_t)length;
    } else if (strcmp(text, "empty") != 0) {
        const int64_t value = integer(text);
        memcpy(m.bytes, &value, m.length = sizeof value);
    }
    return m;
}

static OresVmCGuest* load(const char* folder, const char* name) {
#if defined(__APPLE__)
    const char* library = "guest.dylib";
#else
    const char* library = "guest.so";
#endif
    char path[4096], manifest[8192], digest[65] = "";
    snprintf(path, sizeof path, "%s/atto_%s/manifest.json", folder, name);
    FILE* file = fopen(path, "r");
    if (!file) bad("no guest", path);
    manifest[fread(manifest, 1, sizeof manifest - 1, file)] = 0;
    fclose(file);
    const char* at = strstr(manifest, "\"sha256\": \"");
    if (!at || sscanf(at + 11, "%64[0-9a-f]", digest) != 1) bad("no digest in", path);
    snprintf(path, sizeof path, "%s/atto_%s/%s", folder, name, library);
    OresVmCGuest* guest = ores_vm_c_guest_load(path, digest);
    if (!guest) bad("cannot load", path);
    return guest;
}

static void check(const Case* c, int turn, int32_t status, const uint8_t* reply, uint32_t length) {
    char got[64];
    int64_t value;
    if (status == ORES_VM_C_OK && length == sizeof value) {
        memcpy(&value, reply, sizeof value);
        snprintf(got, sizeof got, "%lld", (long long)value);
    } else if (status == ORES_VM_C_OK) {
        snprintf(got, sizeof got, "%u bytes", length);
    } else {
        snprintf(got, sizeof got, "%s", ores_vm_c_status_name(status));
    }
    if (strcmp(got, c->answers[turn]) == 0) return;
    fprintf(stderr, "  FAIL %s: answer %d is %s, want %s\n", c->name, turn + 1, got, c->answers[turn]);
    atomic_fetch_add(&failures, 1);
}

/* queue is NULL for turns that block. */
static void run_case(const Case* c, int number, OresVmCQueue* queue) {
    char tenant[96];
    snprintf(tenant, sizeof tenant, "%s.%d", c->name, number);
    int32_t status;
    OresVmCVm* vm = ores_vm_c_open_guest(host, tenant, c->guest, c->deadline_ms, &status);
    OresVmCActor* actor = vm ? ores_vm_c_spawn(host, vm, c->kind, &status) : NULL;
    if (!actor) bad(tenant, ores_vm_c_status_name(status));
    if (queue) {
        int started = 0;
        for (int i = 0; i < c->count; ++i) {
            status = ores_vm_c_start(host, actor, c->messages[i].bytes, c->messages[i].length, queue, (uint64_t)i);
            if (status == ORES_VM_C_OK) ++started;
            else check(c, i, status, NULL, 0);
        }
        OresVmCTurnEnd end;
        for (; started; --started) {
            if (ores_vm_c_queue_take(queue, &end, 1) != 1) bad(tenant, "the queue closed");
            check(c, (int)end.token, end.status, end.reply, end.reply_length);
            ores_vm_c_turn_end_free(&end);
        }
    } else {
        for (int i = 0; i < c->count; ++i) {
            uint8_t reply[8];
            uint32_t length = 0;
            status = ores_vm_c_call(host, actor, c->messages[i].bytes, c->messages[i].length, reply, sizeof reply, &length);
            check(c, i, status, reply, length);
        }
    }
    ores_vm_c_begin_shutdown(host, vm);
    const char* end = ores_vm_c_reason_name(ores_vm_c_wait_closed(host, vm));
    if (strcmp(end, c->end) != 0) {
        fprintf(stderr, "  FAIL %s: ended by %s, want %s\n", c->name, end, c->end);
        atomic_fetch_add(&failures, 1);
    }
    ores_vm_c_actor_free(actor);
    ores_vm_c_vm_free(vm);
}
static int only_integers(const Case* c) {
    for (int i = 0; i < c->count; ++i)
        if (!strchr("-0123456789", c->answers[i][0])) return 0;
    return 1;
}
static void* run_job(void* raw) {
    const Job* job = raw;
    run_case(job->c, job->number, NULL);
    if (!only_integers(job->c)) return NULL;
    OresVmCQueue* queue = ores_vm_c_queue_new();
    if (!queue) bad(job->c->name, "no queue");
    run_case(job->c, job->number + TENANTS, queue);
    ores_vm_c_queue_free(queue);
    return NULL;
}

static int read_cases(const char* folder, const char* path, Case* cases) {
    FILE* file = fopen(path, "r");
    if (!file) bad("cannot read", path);
    char line[1024];
    int count = 0;
    while (fgets(line, sizeof line, file)) {
        line[strcspn(line, "\n")] = 0;
        if (!*line || *line == '#') continue;
        char *column[COLUMNS], *rest = line, *word;
        int n = 0;
        for (char* text; (text = strsep(&rest, "\t")); ++n)
            if (n < COLUMNS) column[n] = text;
        if (n != COLUMNS || count == MAX_CASES) bad("bad case", line);
        Case* c = &cases[count++];
        snprintf(c->name, sizeof c->name, "%s", column[0]);
        c->guest = load(folder, column[1]);
        c->kind = (uint32_t)integer(column[2]);
        c->deadline_ms = (uint32_t)integer(column[3]);
        for (; (word = strsep(&column[4], " ")); ++c->count) {
            if (c->count == MAX_MESSAGES) bad("too many messages", c->name);
            c->messages[c->count] = message(word);
        }
        int answers = 0;
        for (; (word = strsep(&column[5], " ")); ++answers)
            if (answers < c->count) snprintf(c->answers[answers], sizeof c->answers[0], "%s", word);
        if (answers != c->count) bad("not one answer for each message", c->name);
        snprintf(c->end, sizeof c->end, "%s", column[6]);
    }
    fclose(file);
    if (!count) bad("no cases in", path);
    return count;
}

int main(int argc, char** argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s GUESTS_FOLDER CASES_TSV\n", argv[0]); return 2; }
    if (ores_vm_c_api_version() < 2) { fprintf(stderr, "libtenantvm is too old\n"); return 2; }
    static Case cases[MAX_CASES];
    const int count = read_cases(argv[1], argv[2], cases);
    host = ores_vm_c_host_new(8, 1000);
    if (!host) { fprintf(stderr, "no host\n"); return 2; }
    for (int i = 0; i < count; ++i) {
        const int before = atomic_load(&failures);
        run_case(&cases[i], 0, NULL);
        printf("  %-28s %s\n", cases[i].name, atomic_load(&failures) == before ? "ok" : "FAILED");
    }
    static pthread_t threads[MAX_CASES * TENANTS];
    static Job jobs[MAX_CASES * TENANTS];
    for (int i = 0; i < count * TENANTS; ++i) {
        jobs[i] = (Job){&cases[i / TENANTS], i % TENANTS};
        if (pthread_create(&threads[i], NULL, run_job, &jobs[i]) != 0) { perror("thread"); return 2; }
    }
    for (int i = 0; i < count * TENANTS; ++i) pthread_join(threads[i], NULL);
    ores_vm_c_host_free(host);
    for (int i = 0; i < count; ++i) ores_vm_c_guest_free(cases[i].guest);
    if (atomic_load(&failures)) { printf("ATTO_SUITE_FAIL: %d\n", atomic_load(&failures)); return 1; }
    printf("ATTO_SUITE_PASS: %d cases, then %d tenants at once\n", count, count * TENANTS);
    return 0;
}
