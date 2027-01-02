/* Dedicated hosted profile. Compile this translation unit instead of the
 * standalone runtime so only this profile accesses its private worker TLS. */
#include "actor_runtime.c"

enum phase { STARTING, READY, REPLIED, CONSUMED };
typedef struct { enum phase phase; int64_t reply; } Completion;
static Completion completions[8];
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;

static Completion *current(int32_t index) {
    if (!active_actor || active_actor->type_id != index || index < 0 || index >= 8)
        hard_abort();
    return &completions[index];
}

void atto_supervised_ready(int32_t index) {
    Completion *c = current(index);
    pthread_mutex_lock(&gate);
    if (c->phase != STARTING) hard_abort();
    c->phase = READY;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&gate);
}

void atto_supervised_reply(int32_t index, int64_t reply) {
    Completion *c = current(index);
    pthread_mutex_lock(&gate);
    if (c->phase != READY) hard_abort();
    c->reply = reply;
    c->phase = REPLIED;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&gate);
}

/* self.end seals the mailbox before the root can observe the copied reply.
 * The worker still owns its arena until the runtime joins it. */
void atto_supervised_reply_end(int32_t index, int64_t reply) {
    (void)current(index);
    pthread_mutex_lock(&active_actor->lock);
    if (active_actor->closing || active_actor->queue_len) hard_abort();
    active_actor->closing = 1;
    pthread_mutex_unlock(&active_actor->lock);
    atto_supervised_reply(index, reply);
}

/* Exactly one outstanding turn. The root rearms the completion under the
 * publication lock before sending another message to the same mailbox. */
static int32_t run(int32_t stages, int32_t serial, int64_t value,
                   int32_t turns, const int64_t *inputs) {
    if (stages < 1 || stages > 8 || (serial != 0 && serial != 1)) return 1;
    /* The entire chain is known before the first pthread is started. */
    const char *limit = getenv("ATTO_WORKERS_MAX_CHILDREN");
    if (limit) {
        if (limit[0] < '1' || limit[0] > '8' || limit[1] != 0) {
            fputs("E_SPAWN_POLICY\n", stderr);
            return 1;
        }
        if (stages > limit[0] - '0') {
            fputs("E_SPAWN_QUOTA\n", stderr);
            return 1;
        }
    }
    int32_t refs[8];
    for (int32_t i = 0; i < stages; ++i) {
        refs[i] = atto_actor_spawn(i);
        if (!refs[i]) goto fail;
        pthread_mutex_lock(&gate);
        while (completions[i].phase == STARTING) pthread_cond_wait(&changed, &gate);
        if (completions[i].phase != READY) hard_abort();
        pthread_mutex_unlock(&gate);
        fprintf(stderr, "ready %s\n", serial ? "Serial" : "Concurrent");
    }
    for (int32_t turn = 0; turn < turns; ++turn) {
        int32_t i = inputs ? 0 : turn;
        if (inputs) value = inputs[turn];
        if (atto_actor_send(refs[i], value) != 0) goto fail;
        fputs("sent\n", stderr);
        pthread_mutex_lock(&gate);
        while (completions[i].phase == READY) pthread_cond_wait(&changed, &gate);
        if (completions[i].phase != REPLIED) hard_abort();
        value = completions[i].reply;
        completions[i].phase = inputs && turn + 1 < turns ? READY : CONSUMED;
        pthread_mutex_unlock(&gate);
        if (!inputs && turn + 1 < turns) continue;
        /* Only the root writes in this profile. A buffered write can succeed
         * even when the destination rejects the subsequent flush. */
        if (printf("%" PRId64, value) < 0 || fflush(stdout) != 0 || ferror(stdout))
            goto fail;
        fputs("output\n", stderr);
    }
    atto_actor_finish();
    for (int32_t i = 0; i < stages; ++i) fputs("done\n", stderr);
    return 0;
fail:
    atto_actor_finish();
    return 1;
}

int32_t atto_supervised_run(int32_t stages, int32_t serial, int64_t value) {
    return run(stages, serial, value, stages, NULL);
}

int32_t atto_supervised_counter(int32_t turns, const int64_t *inputs) {
    if (!inputs || turns < 1 || turns > 64) return 1;
    return run(1, 1, 0, turns, inputs);
}
