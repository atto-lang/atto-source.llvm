/*
 * Event-sourced durable actors for hosts that are not written in C++.
 *
 * Every operation has three parts, so that the host chooses where it waits for the disk:
 *
 *     for (more = atto_event_sourced_submit_v1(actor, ...); more; more = atto_event_sourced_next_v1(actor))
 *         atto_event_sourced_work_v1(actor);
 *     atto_event_sourced_reply_v1(actor, &reply);
 *
 * Only `work` and opening a store block. The others only compute. Use an actor from one
 * thread at a time. Actors that share a store can work on different threads, but they
 * wait for each other. Nothing here starts a thread or throws.
 *
 * EventSourcedActorV1.hpp explains the meaning of the operations.
 */
#ifndef ATTO_EVENT_SOURCED_HOST_V1_H
#define ATTO_EVENT_SOURCED_HOST_V1_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
#if defined(__GNUC__)
#define ATTO_EVENT_SOURCED_API __attribute__((visibility("default")))
#else
#define ATTO_EVENT_SOURCED_API
#endif

typedef struct atto_event_sourced_store_v1 atto_event_sourced_store_v1;
typedef struct atto_event_sourced_actor_v1 atto_event_sourced_actor_v1;
typedef struct atto_event_sourced_transaction_v1 atto_event_sourced_transaction_v1;

/* Not zero-ended. What a function returns stays valid until the next call for the actor. */
typedef struct {
    const uint8_t *data;
    int64_t length;
} atto_event_sourced_bytes_v1;

typedef struct {
    /* In the order of `Status` in EventSourcedActorV1.hpp: 0 committed, 1 refused,
     * 2 conflict, 3 fault, 4 stale, 5 outcome unknown, 6 unavailable. */
    int32_t status;
    /* This command was stored before. Then there is no state. */
    int32_t duplicate;
    /* The version after the command, if it is stored. */
    int64_t version;
    /* The encoded state, with null data if there is none. */
    atto_event_sourced_bytes_v1 state;
    /* The reason of a refusal, or a code for what went wrong. */
    atto_event_sourced_bytes_v1 detail;
} atto_event_sourced_reply_v1_t;

typedef struct {
    int64_t position;
    atto_event_sourced_bytes_v1 id, operation, type, value;
} atto_event_sourced_effect_v1;

typedef struct {
    int64_t version, replayed, epoch;
    atto_event_sourced_bytes_v1 state;
} atto_event_sourced_state_v1;

/* A SQLite file on a local disk. The path is absolute. Null if it fails, and then `error`,
 * with room for 64 bytes, holds the zero-ended code. Blocks. */
ATTO_EVENT_SOURCED_API atto_event_sourced_store_v1 *atto_event_sourced_store_open_v1(
    atto_event_sourced_bytes_v1 path, atto_event_sourced_bytes_v1 tenant, char *error);
/* Several files that are one store. The name of an actor decides in which one it lives, so
 * always give the same files in the same order. Each file stores its place, and another order
 * is refused. A file that already has actors cannot become one of several, and a file that is
 * one of several does not open alone. `error` has room for 512 bytes here. Blocks, and waits up
 * to 12 seconds if another program opens them at the same moment or was killed while it did.
 *
 * Everything else stays the same. Transactions can have actors in different files. Call
 * atto_event_sourced_store_finish_open_v1 every few seconds. */
ATTO_EVENT_SOURCED_API atto_event_sourced_store_v1 *atto_event_sourced_store_open_several_v1(
    const atto_event_sourced_bytes_v1 *paths, int64_t count, atto_event_sourced_bytes_v1 tenant, char *error);
/* Ends transactions that a program has left open, for example because it crashed. Until then
 * their actors take no command, unless somebody opens them. One is ended when a second call
 * still finds it, so a program has the time in between to finish its own. Returns for how many
 * actors it did that. Does nothing for a store of one journal. Blocks. */
ATTO_EVENT_SOURCED_API int64_t atto_event_sourced_store_finish_open_v1(atto_event_sourced_store_v1 *);
/* The same journal on several computers. The directory holds journal.conf and the
 * certificates, which atto-eventlog.rs describes. Null if it fails, and then `error`, with
 * room for 512 bytes, says why.
 *
 * NOT_BUILT_IN means that the library was built without this. Compile EventSourcedHostV1.cpp
 * with ATTO_EVENT_SOURCED_NODES defined as the header that has EventlogStorage, in quotes,
 * and link libatto_eventlog_c. Both are in capi/ of atto-eventlog.rs. */
ATTO_EVENT_SOURCED_API atto_event_sourced_store_v1 *atto_event_sourced_store_open_nodes_v1(
    atto_event_sourced_bytes_v1 directory, char *error);
/* Several groups of computers that are one store, each with a directory as above. The rules
 * for several files hold here too. Each group needs all of its nodes when it is opened as one
 * of several for the first time, or the error is JOURNAL_OUTDATED. After that, most of them are
 * enough. All groups have the same tenant, or the error is DIFFERENT_TENANTS.
 *
 * Call both atto_event_sourced_store_renew_v1 and atto_event_sourced_store_finish_open_v1. While
 * a group does not answer, a transaction or an opening that needs it can take half a minute, and
 * the store does not renew the leases of the other groups in all of this time. Then another
 * program can take their actors. */
ATTO_EVENT_SOURCED_API atto_event_sourced_store_v1 *atto_event_sourced_store_open_several_nodes_v1(
    const atto_event_sourced_bytes_v1 *directories, int64_t count, char *error);
/* Call this several times in each lease if the storage is on other computers. Blocks. */
ATTO_EVENT_SOURCED_API void atto_event_sourced_store_renew_v1(atto_event_sourced_store_v1 *);
/* After all its actors are freed. */
ATTO_EVENT_SOURCED_API void atto_event_sourced_store_close_v1(atto_event_sourced_store_v1 *);

/* `program` is the constant `atto_event_sourced_program_v1` of a compiled actor, and it
 * must outlive the result. Null and `error` as above. Does not block. */
ATTO_EVENT_SOURCED_API atto_event_sourced_actor_v1 *atto_event_sourced_actor_new_v1(
    atto_event_sourced_store_v1 *, const void *program, atto_event_sourced_bytes_v1 key, char *error);
/* Forgets the actor. It writes nothing: use release first, so the next owner need not wait. */
ATTO_EVENT_SOURCED_API void atto_event_sourced_actor_free_v1(atto_event_sourced_actor_v1 *);

/* These start an operation. 1 means that there is work, and 0 that the reply is there. */

/* Becomes the only owner and recovers the state. First, and once. The reply is committed
 * if that worked. Its detail is HELD if another computer still has the actor, or if somebody
 * else is ending its transaction at the moment. Then try again. */
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_open_v1(atto_event_sourced_actor_v1 *);
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_submit_v1(
    atto_event_sourced_actor_v1 *, atto_event_sourced_bytes_v1 operation, atto_event_sourced_bytes_v1 command);
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_confirm_v1(
    atto_event_sourced_actor_v1 *, atto_event_sourced_bytes_v1 operation, int64_t position);
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_save_v1(atto_event_sourced_actor_v1 *);
/* The actor takes no operation after this one. */
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_release_v1(atto_event_sourced_actor_v1 *);

/* Does the work that waits. Blocks until the data is safe. */
ATTO_EVENT_SOURCED_API void atto_event_sourced_work_v1(atto_event_sourced_actor_v1 *);
/* Uses the result. 1 means that there is more work, and 0 that the reply is there. */
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_next_v1(atto_event_sourced_actor_v1 *);

ATTO_EVENT_SOURCED_API void atto_event_sourced_reply_v1(const atto_event_sourced_actor_v1 *, atto_event_sourced_reply_v1_t *);
ATTO_EVENT_SOURCED_API void atto_event_sourced_state_of_v1(const atto_event_sourced_actor_v1 *, atto_event_sourced_state_v1 *);
/* 1 if the actor takes no more commands. Then free it and open it again. An actor can also
 * stop after a reply that says committed: a transaction between files is stored for good, but
 * this actor has not seen its part yet. Opening it again settles that. */
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_stopped_v1(const atto_event_sourced_actor_v1 *);
/* Gives the oldest effect to send and forgets it here. 0 if there is none. */
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_take_effect_v1(atto_event_sourced_actor_v1 *, atto_event_sourced_effect_v1 *);

/*
 * One command for each of several actors. Either all of the actors change or none does, also
 * after a crash. EventSourcedTransactionV1.hpp explains it. If the actors are in different
 * files, they change one after the other, see EventSourcedJournalsV1.hpp. Then the version
 * in the reply for a duplicate is 0.
 *
 *     for (more = atto_event_sourced_transaction_commit_v1(transaction, ...); more;
 *          more = atto_event_sourced_transaction_next_v1(transaction))
 *         atto_event_sourced_transaction_work_v1(transaction);
 *     atto_event_sourced_transaction_reply_v1(transaction, &reply);
 *
 * Use none of the actors from `commit` until the reply is there. An actor that is used
 * before stops all of them with OUTCOME_UNKNOWN, and so does freeing the transaction.
 */
typedef struct {
    /* As for one command. Refused if at least one actor said no. Then none has changed. */
    int32_t status;
    /* The transaction is stored, now or before. Then atto_event_sourced_reply_v1 gives the
     * part of each actor. In a refused transaction all of them are refused, and the detail is
     * empty for an actor that would have said yes. Otherwise the actors have no new reply. */
    int32_t stored;
    /* The first actor that said no or has the problem, counted from 0. -1 if it is none of them. */
    int64_t part;
    /* Its reason, or a code for what went wrong. Valid until the next call for the transaction. */
    atto_event_sourced_bytes_v1 detail;
} atto_event_sourced_transaction_reply_v1_t;

/* The actors are different ones of the same store, at most 64. The first commit says if they
 * are not. They must outlive the result. Does not block. */
ATTO_EVENT_SOURCED_API atto_event_sourced_transaction_v1 *atto_event_sourced_transaction_new_v1(
    atto_event_sourced_actor_v1 *const *actors, int64_t count);
ATTO_EVENT_SOURCED_API void atto_event_sourced_transaction_free_v1(atto_event_sourced_transaction_v1 *);
/* Starts it, with one command for each actor. 1 means that there is work, and 0 that the
 * reply is there. To retry, use the same operation ID, actors and commands, in any order. */
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_transaction_commit_v1(
    atto_event_sourced_transaction_v1 *, atto_event_sourced_bytes_v1 operation, const atto_event_sourced_bytes_v1 *commands);
/* Like those for one actor. Only `work` blocks. */
ATTO_EVENT_SOURCED_API void atto_event_sourced_transaction_work_v1(atto_event_sourced_transaction_v1 *);
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_transaction_next_v1(atto_event_sourced_transaction_v1 *);
ATTO_EVENT_SOURCED_API void atto_event_sourced_transaction_reply_v1(
    const atto_event_sourced_transaction_v1 *, atto_event_sourced_transaction_reply_v1_t *);

/*
 * The commands of an Atto program to its event-sourced actors, and the answers, as the text
 * that std.distributed.transaction uses. EventSourcedCallsV1.hpp describes it. This opens the
 * actors by itself, so a compiler needs nothing else from here.
 *
 * Use a store either for this or for the functions above, because both take an actor from
 * the other one. Use it from one thread at a time. */
typedef struct atto_event_sourced_calls_v1 atto_event_sourced_calls_v1;

/* `programs` are as for an actor, one for each type. They and the store must outlive the
 * result. At most `most_open` actors stay open while nobody uses them. Null if it fails, and
 * then `error`, with room for 64 bytes, holds the zero-ended code. Does not block. */
ATTO_EVENT_SOURCED_API atto_event_sourced_calls_v1 *atto_event_sourced_calls_new_v1(
    atto_event_sourced_store_v1 *, const void *const *programs, int64_t count, int64_t most_open, char *error);
/* Lets go of all actors, so that other programs need not wait. Blocks. */
ATTO_EVENT_SOURCED_API void atto_event_sourced_calls_free_v1(atto_event_sourced_calls_v1 *);
/* Answers all of them. Requests that come together share disk writes, and those for the same
 * actor are done in their order. 0 if there is not enough memory. Then nobody knows which of
 * them are stored. Blocks. */
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_calls_run_v1(
    atto_event_sourced_calls_v1 *, const atto_event_sourced_bytes_v1 *requests, int64_t count);
/* The answer to a request of the last run, counted from 0. Valid until the next run. The
 * result is 1 if another program has one of the actors. Then nothing is stored, and the same
 * request can succeed a moment later. */
ATTO_EVENT_SOURCED_API int32_t atto_event_sourced_calls_answer_v1(
    const atto_event_sourced_calls_v1 *, int64_t index, atto_event_sourced_bytes_v1 *out);
/* As atto_event_sourced_store_finish_open_v1. Use this one instead, because it knows which
 * actors are open here. Blocks. */
ATTO_EVENT_SOURCED_API int64_t atto_event_sourced_calls_finish_open_v1(atto_event_sourced_calls_v1 *);

#ifdef __cplusplus
}
#endif
#endif
