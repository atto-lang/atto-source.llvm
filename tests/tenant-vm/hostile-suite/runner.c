/* Reference runner for the hostile tenant suite. README.md has the rules. Plain C, on the C API only. */
#include "oreslang/runtime/TenantVmCApi.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { COLUMNS = 8, MAX_CASES = 256 };
typedef struct {
    char name[64];
    int64_t op, a, b;
    uint32_t deadline_ms;
    char status[64], reason[64], reply[32];
} Case;

static OresVmCHost* host;
static OresVmCGuest* guest;
static OresVmCActor* neighbour;
static int64_t neighbour_state, peer;
static atomic_int failures, running;

/* Returns 0, so that a check can fail and return in one statement. */
__attribute__((format(printf, 1, 2))) static int fail(const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    flockfile(stderr);
    fputs("  FAIL ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    funlockfile(stderr);
    va_end(arguments);
    atomic_fetch_add(&failures, 1);
    return 0;
}

static int64_t number(const char* text) {
    if (strcmp(text, "@peer") == 0) return peer;
    char* end;
    const int64_t value = text[0] == '-' ? strtoll(text, &end, 0) : (int64_t)strtoull(text, &end, 0);
    if (!*text || *end) { fprintf(stderr, "bad number in cases: %s\n", text); exit(2); }
    return value;
}
static int allowed(const char* list, const char* name) {
    const size_t n = strlen(name);
    for (const char* at = list; at; at = strchr(at, '|') ? strchr(at, '|') + 1 : NULL)
        if (strncmp(at, name, n) == 0 && (at[n] == '|' || at[n] == 0)) return 1;
    return 0;
}
static int32_t turn(OresVmCActor* actor, int64_t op, int64_t a, int64_t b, int64_t* reply) {
    const int64_t input[3] = {op, a, b};
    uint32_t length = 0;
    *reply = 0;
    const int32_t status = ores_vm_c_call(host, actor, (const uint8_t*)input, sizeof input, (uint8_t*)reply, sizeof *reply, &length);
    return status == ORES_VM_C_OK && length != sizeof *reply ? -1 : status;
}
static void neighbour_unharmed(const char* after) {
    int64_t reply;
    const int32_t status = turn(neighbour, 0, 1, 0, &reply);
    ++neighbour_state;
    if (status != ORES_VM_C_OK || reply != neighbour_state)
        fail("%s: the neighbour got %s, state %lld, want %lld", after, ores_vm_c_status_name(status),
             (long long)reply, (long long)neighbour_state);
}

static int run_case(const Case* c, const char* tenant) {
    int32_t status;
    OresVmCVm* vm = ores_vm_c_open_guest(host, tenant, guest, c->deadline_ms, &status);
    if (!vm) return fail("%s: open: %s", c->name, ores_vm_c_status_name(status));
    OresVmCActor* actor = ores_vm_c_spawn(host, vm, 0, &status);
    if (!actor) return fail("%s: spawn: %s", c->name, ores_vm_c_status_name(status));
    int64_t reply;
    status = turn(actor, c->op, c->a, c->b, &reply);
    int ok = 1;
    if (!allowed(c->status, ores_vm_c_status_name(status)))
        ok = fail("%s: status %s, want %s", c->name, ores_vm_c_status_name(status), c->status);
    if (strcmp(c->reply, "nonzero") == 0) {
        if (!reply) ok = fail("%s: reply 0", c->name);
    } else if (strcmp(c->reply, "*") != 0 && strcmp(c->reply, "-") != 0 && reply != number(c->reply)) {
        ok = fail("%s: reply %lld, want %s", c->name, (long long)reply, c->reply);
    }
    if (strcmp(c->reason, "-") == 0) {
        if ((status = turn(actor, 0, 0, 0, &reply)) != ORES_VM_C_OK)
            ok = fail("%s: the tenant should live on, got %s", c->name, ores_vm_c_status_name(status));
        ores_vm_c_kill(host, vm);
        ores_vm_c_wait_closed(host, vm);
    } else {
        if (status == ORES_VM_C_OK) ores_vm_c_kill(host, vm); /* already a failure; do not wait forever */
        const char* reason = ores_vm_c_reason_name(ores_vm_c_wait_closed(host, vm));
        if (!allowed(c->reason, reason)) ok = fail("%s: ended by %s, want %s", c->name, reason, c->reason);
    }
    ores_vm_c_actor_free(actor);
    ores_vm_c_vm_free(vm);
    return ok;
}

static void* run_beside_others(void* raw) {
    const Case* c = raw;
    char tenant[80];
    for (int round = 0; round < 5; ++round) {
        snprintf(tenant, sizeof tenant, "%s.%d", c->name, round);
        run_case(c, tenant);
    }
    atomic_fetch_sub(&running, 1);
    return NULL;
}
static void* spin(void* actor) {
    int64_t reply;
    const int32_t status = turn(actor, 6, 0, 0, &reply);
    if (status != ORES_VM_C_TENANT_FAILED) fail("killed turn returned %s", ores_vm_c_status_name(status));
    return NULL;
}

static int read_cases(const char* path, Case* cases) {
    FILE* file = fopen(path, "r");
    if (!file) { perror(path); exit(2); }
    char line[512];
    int count = 0;
    while (fgets(line, sizeof line, file)) {
        line[strcspn(line, "\n")] = 0;
        if (!*line || *line == '#') continue;
        char* column[COLUMNS];
        int n = 0;
        for (char *at = line, *tab; at; at = tab ? tab + 1 : NULL) {
            tab = strchr(at, '\t');
            if (tab) *tab = 0;
            if (n < COLUMNS) column[n] = at;
            ++n;
        }
        if (n != COLUMNS || count == MAX_CASES) { fprintf(stderr, "bad case line %d: %s\n", count + 1, line); exit(2); }
        Case* c = &cases[count++];
        snprintf(c->name, sizeof c->name, "%s", column[0]);
        c->op = number(column[1]);
        c->a = number(column[2]);
        c->b = number(column[3]);
        c->deadline_ms = (uint32_t)number(column[4]);
        snprintf(c->status, sizeof c->status, "%s", column[5]);
        snprintf(c->reason, sizeof c->reason, "%s", column[6]);
        snprintf(c->reply, sizeof c->reply, "%s", column[7]);
    }
    fclose(file);
    if (!count) { fprintf(stderr, "no cases\n"); exit(2); }
    return count;
}

int main(int argc, char** argv) {
    if (argc != 4) { fprintf(stderr, "usage: %s GUEST_LIBRARY SHA256 CASES_TSV\n", argv[0]); return 2; }
    if (ores_vm_c_api_version() < 1) { fprintf(stderr, "libtenantvm is too old\n"); return 2; }
    int32_t status;
    int64_t reply;
    char wrong[65];
    memset(wrong, '0', 64);
    wrong[64] = 0;
    if (ores_vm_c_guest_load(argv[1], wrong)) fail("a wrong digest was accepted");
    guest = ores_vm_c_guest_load(argv[1], argv[2]);
    host = ores_vm_c_host_new(8, 1000);
    if (!guest || !host) { fprintf(stderr, "no guest or no host\n"); return 2; }

    OresVmCVm* vm = ores_vm_c_open_guest(host, "neighbour", guest, 2000, &status);
    neighbour = vm ? ores_vm_c_spawn(host, vm, 0, &status) : NULL;
    if (!neighbour) { fprintf(stderr, "neighbour: %s\n", ores_vm_c_status_name(status)); return 2; }
    neighbour_state = 0x5ec4e7;
    if (turn(neighbour, 0, neighbour_state, 0, &reply) != ORES_VM_C_OK || reply != neighbour_state) fail("neighbour's first turn");
    if (turn(neighbour, 9, 0, 0, &peer) != ORES_VM_C_OK || !peer) fail("neighbour's spawn");

    static Case cases[MAX_CASES];
    const int count = read_cases(argv[3], cases);
    for (int i = 0; i < count; ++i) {
        const int ok = run_case(&cases[i], "attacker");
        printf("  %-28s %s\n", cases[i].name, ok ? "ok" : "FAILED");
        neighbour_unharmed(cases[i].name);
    }

    pthread_t threads[MAX_CASES];
    atomic_store(&running, count);
    for (int i = 0; i < count; ++i)
        if (pthread_create(&threads[i], NULL, run_beside_others, &cases[i]) != 0) { perror("thread"); return 2; }
    int turns = 0;
    for (; atomic_load(&running); ++turns) neighbour_unharmed("all at once");
    for (int i = 0; i < count; ++i) pthread_join(threads[i], NULL);
    printf("  %d attackers at once, 5 rounds: the neighbour did %d correct turns meanwhile\n", count, turns);

    static uint8_t large[1 << 20];
    uint32_t length;
    if ((status = ores_vm_c_call(host, neighbour, large, sizeof large, NULL, 0, &length)) != ORES_VM_C_PAYLOAD_TOO_LARGE)
        fail("large payload: %s", ores_vm_c_status_name(status));
    if (ores_vm_c_spawn(host, vm, 1, &status) || status != ORES_VM_C_BAD_KIND) fail("bad kind: %s", ores_vm_c_status_name(status));
    if (ores_vm_c_open_guest(host, "neighbour", guest, 2000, &status) || status != ORES_VM_C_DUPLICATE_TENANT)
        fail("duplicate tenant: %s", ores_vm_c_status_name(status));

    OresVmCVm* spinning = ores_vm_c_open_guest(host, "spinning", guest, 60000, &status);
    OresVmCActor* spinner = spinning ? ores_vm_c_spawn(host, spinning, 0, &status) : NULL;
    if (!spinner) { fprintf(stderr, "spinning: %s\n", ores_vm_c_status_name(status)); return 2; }
    pthread_t caller;
    if (pthread_create(&caller, NULL, spin, spinner) != 0) { perror("thread"); return 2; }
    usleep(50000);
    ores_vm_c_kill(host, spinning);
    if ((status = ores_vm_c_wait_closed(host, spinning)) != ORES_VM_C_REASON_HOST_KILL) fail("kill: %s", ores_vm_c_reason_name(status));
    pthread_join(caller, NULL);
    neighbour_unharmed("kill");

    ores_vm_c_actor_free(spinner);
    ores_vm_c_vm_free(spinning);
    ores_vm_c_actor_free(neighbour);
    ores_vm_c_vm_free(vm);
    ores_vm_c_host_free(host);
    ores_vm_c_guest_free(guest);
    if (atomic_load(&failures)) { printf("HOSTILE_SUITE_FAIL: %d\n", atomic_load(&failures)); return 1; }
    printf("HOSTILE_SUITE_PASS: %d cases\n", count);
    return 0;
}
