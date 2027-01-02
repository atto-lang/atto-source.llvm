#ifndef ATTO_SAVED_ACTORS_V1_H
#define ATTO_SAVED_ACTORS_V1_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Actors that outlive their process, one for each key, for a C or C++ program
 * that hosts a compiled guest: scripts/build-native-source-cli.sh links its
 * object, named by ATTO_SAVED_ACTOR_HOST, with the guest and the runtime. The
 * guest's `main` never runs.
 *
 * The actors are the guest's ordinary general actors. They take no constructor
 * arguments; they receive int, bool or String; and their state holds int, bool,
 * String, enums of those, Array and InvertedArray. Each message is one turn: the
 * message, the actor's next state and its outputs are saved in one SQLite
 * transaction, or none of them. If a receive fails, nothing of it is kept, and
 * the key stops with the message still waiting. A receive that was running when
 * the process ended runs again. So a receive may run more than once, and it is
 * saved once.
 *
 * The file has the tables of atto-source.java and atto-source.net, and a key has
 * the same shard there. Any of them can continue an actor that another one saved.
 *
 * A table divides its keys among shards. A shard runs one message at a time.
 * Every shard has one actor of the runtime, which is loaded with the key whose
 * turn it is: memory and actor limits depend on the shards, not on the keys.
 * A receive that waits holds no thread.
 *
 * Storage happens on the calling thread, or on that of another caller that saves at the
 * same time. Different threads may use a host at the same time, except to close it. No
 * thread is made besides the carriers.
 *
 * This is trusted host code. Loading a version runs code that the host vouches
 * for; the SHA-256 only makes sure that it is the file that was meant. */
typedef struct AttoSavedHostV1 AttoSavedHostV1;
typedef struct AttoSavedTableV1 AttoSavedTableV1;
typedef enum {
    ATTO_SAVED_OK = 0,
    ATTO_SAVED_DUPLICATE = 1,   /* this message was accepted before */
    ATTO_SAVED_IDLE = 2,        /* no key of this shard has work */
    ATTO_SAVED_BUSY = 3,        /* a message of this shard is running */
    ATTO_SAVED_STOPPED = 4,     /* the key failed, and waits for atto_saved_resume */
    ATTO_SAVED_STALE_EPOCH = 5, /* the shard has moved since */
    ATTO_SAVED_ERROR = 6,       /* nothing was changed, as far as is known */
    ATTO_SAVED_NOT_OWNER = 7    /* another process runs the shard */
} AttoSavedStatusV1;
/* Why the last call of this thread returned STOPPED or ERROR. */
const char *atto_saved_error(void);

typedef enum { ATTO_SAVED_INT = 1, ATTO_SAVED_BOOL = 2, ATTO_SAVED_STRING = 3 } AttoSavedKindV1;
typedef struct {
    AttoSavedKindV1 kind;
    int64_t number; /* also of a bool */
    const char *text;
    size_t text_bytes;
} AttoSavedValueV1;
/* Takes one output of a key. Nonzero if it was not taken: the key then stops, and
 * the output is offered again later. An output can come twice, with the same ID.
 * It may call the functions below, also atto_saved_tell for the same key. */
typedef int (*AttoSavedSinkV1)(void *context, const char *key, const char *output_id, const AttoSavedValueV1 *value);

/* `options` are runtime options of a compiled program, such as "--carriers", "2". */
AttoSavedStatusV1 atto_saved_open(int count, const char *const *options, AttoSavedHostV1 **out);
/* Load a version that scripts/build-actor-image.sh made. The program is version 1. */
AttoSavedStatusV1 atto_saved_load(AttoSavedHostV1 *host, const char *path, const char *sha256, uint64_t *version);
/* Drops the turns that are running; their messages wait in the file. Closes the
 * tables as well. */
void atto_saved_close(AttoSavedHostV1 *host);

typedef struct {
    const char *file, *tenant, *domain, *actor; /* `actor` is the name of the type */
    uint64_t version;                           /* every shard starts on it */
    uint32_t shards;
    AttoSavedSinkV1 sink;
    void *context;
    /* Optional: lets `atto deploy` change the version, shard by shard. The host opens
     * the endpoint, with a store if a promoted version should outlive the process,
     * and calls atto_deploy_control_poll_v1 from one thread. It closes the endpoint
     * before the host. If the store has a version, the table starts on that one; if that
     * fails it starts on `version`. Keys that the version cannot read stop, but do not
     * keep the table from opening. atto_saved_error tells of both, also with OK. Do not
     * call atto_saved_move for this table. */
    struct AttoDeployControlV1 *deploy;
    const char *deploy_name; /* null: the name of the actor */
    /* How long a message ID is recognized after the message was accepted, so that it
     * does not run twice: 0 for 7 days, negative for ever. Later its receipt is removed
     * from the file, a few at a time, while the host starts messages. A receipt stays
     * until the message has run and its outputs were delivered. */
    int64_t remember_ms;
    /* Optional: share the shards with other processes that use the same file, also those of
     * atto-source.java and atto-source.net, all with the same number of shards. A name for
     * reading the file; it need not be unique. After `lease_ms` without atto_saved_share
     * the others count this process as dead: 0 for 10 seconds. */
    const char *share_as;
    int64_t lease_ms;
} AttoSavedTableOptionsV1;
/* Without `deploy`, refused if this version cannot take up what the file holds. */
AttoSavedStatusV1 atto_saved_table_open(AttoSavedHostV1 *host, const AttoSavedTableOptionsV1 *options, AttoSavedTableV1 **out);

/* Store a message for a key: OK or DUPLICATE. Repeat it with the same ID if the
 * outcome is unknown. The first message of a key also makes its first state, for
 * which on_start runs to its end. */
AttoSavedStatusV1 atto_saved_tell(AttoSavedTableV1 *table, const char *key, const char *message_id, const AttoSavedValueV1 *value);
int atto_saved_shard(AttoSavedTableV1 *table, const char *key, uint32_t *shard);
/* Say that this process is alive, take and give back shards, and look for messages that
 * other processes accepted. Any process may accept a message; the one that has the key's
 * shard runs it. Call it in the loop that starts messages, also when there is nothing to
 * do. Most calls only ask the file if something changed. After ERROR, call it again.
 *
 * If the calls stop for the time of the lease, the others take the shards. That is safe
 * also when this process was only slow: it can then save nothing more for them, and gets
 * NOT_OWNER from the functions below. Finish what was started all the same. A key that
 * stopped is tried again by the next process that has its shard. */
AttoSavedStatusV1 atto_saved_share(AttoSavedTableV1 *table);
/* 1 if this process has the shard now. Another one may take it at any time. */
int atto_saved_runs(AttoSavedTableV1 *table, uint32_t shard);
/* Start the oldest message of the shard's next key. */
AttoSavedStatusV1 atto_saved_start(AttoSavedTableV1 *table, uint32_t shard);
/* Save the message that was started, once it has ended: OK or STOPPED. BUSY if it
 * has not ended after `wait_ms`; negative waits for it. IDLE if none was started.
 * OK also if `atto deploy` took the message back: it runs again on the other version.
 * `key`, which may be null, names the key until this thread's next call. */
AttoSavedStatusV1 atto_saved_finish(AttoSavedTableV1 *table, uint32_t shard, int64_t wait_ms, const char **key);
/* Both. */
AttoSavedStatusV1 atto_saved_dispatch(AttoSavedTableV1 *table, uint32_t shard, const char **key);
/* STOPPED, with the reason, or OK. */
AttoSavedStatusV1 atto_saved_key(AttoSavedTableV1 *table, const char *key);
/* Names the stopped keys one by one, in order: STOPPED with the next key after `after` and its
 * reason in atto_saved_error, or OK with null if there are no more. Null begins. `key` is
 * valid until this thread's next call. */
AttoSavedStatusV1 atto_saved_next_stopped(AttoSavedTableV1 *table, const char *after, const char **key);
/* How the table is doing, as text that Prometheus and others read: keys that stopped, messages
 * and outputs that wait, and the time of the saves. See "Watching it" in docs/SAVED_ACTORS_V1.md.
 * It counts in the file, so ask every few seconds. `text` is valid until this thread's next call. */
AttoSavedStatusV1 atto_saved_metrics(AttoSavedTableV1 *table, const char **text);
/* Continue a key from its saved state, also after a restart of the process.
 * `discard` drops the oldest message of a key that is stopped. */
AttoSavedStatusV1 atto_saved_resume(AttoSavedTableV1 *table, const char *key, int discard);
/* The same for every key that stopped on `version`. */
uint64_t atto_saved_retry(AttoSavedTableV1 *table, uint64_t version);

/* Let a shard run another version. `epoch`, 1 at first, is the one the caller
 * knows, and becomes the new one. The state of a key that another version saved is
 * converted when its next message runs, and saved together with that message: by
 * the version's `upgrade from` block, by the `downgrade to` block of a loaded
 * version, or without a block if every old field still exists and every new one
 * has a literal. The first use of a version is refused if it cannot convert what
 * the file holds, if it cannot receive a message that waits, or if the versions
 * that the shards run could not take over from it again. A version without the way
 * back is for atto_saved_table_open, once the others have ended. */
AttoSavedStatusV1 atto_saved_move(AttoSavedTableV1 *table, uint32_t shard, uint64_t version, uint64_t *epoch);
/* Convert up to `limit` keys that another version saved and that have no work.
 * All shards must run one version. `after` is the `last` of the previous call, or
 * null; `last` is null once there are no more. */
AttoSavedStatusV1 atto_saved_convert(AttoSavedTableV1 *table, const char *after, uint32_t limit, const char **last,
                                     uint32_t *converted, uint32_t *stopped);
#ifdef __cplusplus
}
#endif
#endif
