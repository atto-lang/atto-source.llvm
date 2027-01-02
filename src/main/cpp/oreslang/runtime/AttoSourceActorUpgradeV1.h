#ifndef ATTO_SOURCE_ACTOR_UPGRADE_V1_H
#define ATTO_SOURCE_ACTOR_UPGRADE_V1_H
#include "AttoCanaryDecideV1.h"
#include "NativeSourceMailActorsV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Hot upgrade of one live general actor, in the same process.
 *
 * An actor image is a second compiled guest, linked as a shared object by
 * scripts/build-actor-image.sh. It exports the same descriptor table as a
 * program, plus the contract table below. Loading an image runs none of it.
 *
 * Publishing an image to an actor changes its code between two turns. The
 * actor keeps its address, mailbox, state and place under its supervisor. It
 * first finishes the receives it has begun, on the code they began with, and
 * starts no others; messages wait. So code of two images never takes turns on
 * one actor. on_start does not run again. A later restart uses the code that is
 * current then.
 *
 * A version may have other messages. The actor then stays on its code until it
 * has handled the last accepted message that the new code cannot read. A new
 * message that the new code cannot read is refused as CLOSED, and one that only
 * the new code can read is refused as FULL until the switch.
 * AttoSourceMailTypesV1.inc says when two messages are the same.
 *
 * A version may have other state fields. Its image then carries the way from the
 * old state to the new one: the blocks written `upgrade from` in the new
 * version or `downgrade to` in the old one, or nothing when every old field
 * still exists and every new one starts from a literal. The new state is built
 * beside the old one, and code and state change together.
 *
 * If a block fails, or the receives take longer than --actor-drain-ms (30000),
 * that actor keeps its old code and its state: "actors" then shows
 * failed=GENERATION, and the operator may publish again. Other actors of the
 * same rollout are not affected. With --actor-drain-policy cancel, or in a deploy
 * that was staged so, such receives are cancelled and old mail is dropped instead,
 * and the actor changes.
 *
 * An image is unloaded only on request and only when no actor and no
 * suspended frame uses it.
 *
 * Class and enum numbers belong to one compiled module. Every value that
 * crosses between actors is therefore written with the sender's layouts and
 * read with the receiver's; the contract says which types are the same. */
enum { ATTO_SOURCE_MAIL_CONTRACT_V1 = 1 };
typedef struct {
    uint32_t abi_version, struct_size;
    const char *messages;
    uint64_t message_bytes;
    const char *init;
    uint64_t init_bytes;
    const char *state;
    uint64_t state_bytes;
} AttoSourceMailContractV1;
/* One contract for each descriptor, in the same order. */
extern const AttoSourceMailContractV1 atto_source_mail_contract_table_v1[];

/* `atto_source_mail_arguments_v1`, one for each descriptor in the same order: what
 * the constructor takes, such as "customer:String,number:int". A type that cannot
 * choose the actors of a rollout is `other`; the shapes do not tell it, because an
 * enum, a reference and a double are an int there. Only operators see the names,
 * and they may differ between versions that fit together. An object of an older
 * compiler has no such table, so it is looked up by name. */
typedef struct {
    const char *text;
    uint64_t bytes;
} AttoSourceMailArgumentsV1;

/* `atto_source_mail_outside_v1`, in the same order: the first thing in a receive
 * that reaches outside the actor, such as "await". Empty: it only changes the
 * state of the actor, sends and prints, so it can run on a hidden copy of an actor
 * that does neither. An object of an older compiler has no such table. */
typedef struct {
    const char *text;
    uint64_t bytes;
} AttoSourceMailOutsideV1;

/* `atto_source_mail_code_v1`: a SHA-256 for the code outside the actors, then at
 * `ATTO_SOURCE_MAIL_CODE_FIRST` one of 32 bytes for each descriptor in the same
 * order. Two programs have the same one for a type when everything that its code
 * can reach is the same. Only operators see them, and an older compiler writes
 * none, so the table is looked up by name. */
enum { ATTO_SOURCE_MAIL_CODE_V1 = 1, ATTO_SOURCE_MAIL_CODE_FIRST = 40 };
typedef struct {
    uint32_t abi_version, actor_count;
    uint8_t main[32];
} AttoSourceMailCodeV1;

enum { ATTO_SOURCE_MAIL_SCHEMA_V1 = 1 };
/* One state field, written `name:type` as in the contract. An enum value takes
 * several cells. The default is the literal that a new field starts from; it
 * is left out when a start hook would replace it. An array has no default; its
 * default_word is 1 if a new one starts without elements. */
typedef struct {
    const char *text;
    uint64_t text_bytes, cells, has_default;
    int64_t default_word;
    const char *default_text;
    uint64_t default_bytes;
} AttoSourceMailFieldV1;
/* One block. The hook takes no captures and never suspends. While it runs,
 * state_get(i) reads cell i of the old state and state_set(i) writes cell i of
 * the new one. `fields` is the other version's complete state, and its order
 * decides those cells: the old ones for `upgrade from`, the new ones for
 * `downgrade to`. The hook writes every cell, except those of an array that
 * starts without elements. The value for another array is its old cell. */
typedef struct {
    uint64_t reverse; /* 1 for `downgrade to` */
    const AttoSourceMailFieldV1 *fields;
    uint64_t field_count;
    OresSourceMailCallbacksV1 hook;
} AttoSourceMailMigrationV1;
typedef struct {
    uint32_t abi_version, struct_size;
    const AttoSourceMailFieldV1 *fields;
    uint64_t field_count;
    const AttoSourceMailMigrationV1 *migrations;
    uint64_t migration_count;
} AttoSourceMailSchemaV1;
/* One schema for each descriptor, in the same order. An image without this
 * table is accepted, but its actors only change to code with the same state. */
extern const AttoSourceMailSchemaV1 atto_source_mail_schema_table_v1[];

/* The operator speaks a line protocol on a stream socket that it hands to the
 * process as --actor-control-fd N. Holding that socket is the authority; the
 * guest never sees it. Requests:
 *   actors                              one "actor ..." line each, then ok
 *   images                              one "image ..." line each, then ok
 *   load SHA256 PATH                    ok image=N
 *   publish ACTOR IMAGE GENERATION      ok generation=N
 *   rollback ACTOR GENERATION           ok generation=N
 *   restore ACTOR GENERATION CHANGES    ok generation=N; to the state kept from
 *                                       before the upgrade, losing at most CHANGES
 *                                       changes of the state since
 *   accept ACTOR GENERATION             ok; the kept state is given up
 *   unload IMAGE                        ok
 *   rollout STABLE CANDIDATE SHARE SALT GENERATION TYPE
 *                                       ok generation=N
 *   rollouts                            one "rollout ..." line each, then ok
 *   progress TYPE                       ok generation=N moved=N waiting=N
 *                                       failed=N other=N
 *   canary STABLE CANDIDATE SHARES SAMPLES MILLISECONDS FAILURES SALT
 *          GENERATION TYPE            ok generation=N
 *   canary-cancel TYPE                  ok generation=N
 *   canaries                            one "canary ..." line each, then ok
 * A canary is a rollout that raises its own share. SHARES are rising steps
 * separated by commas, the last 10000. A step passes once the candidate has
 * completed SAMPLES receives in it, or if it has no actor. The candidate is
 * taken back from everyone after more than FAILURES failures in all, or when a
 * step has not passed after MILLISECONDS. Failures are failed receives, start
 * and tear_down hooks, and migrations that left an actor on its old code. The
 * canary goes on if the operator goes away. It needs the way back for its
 * whole length, also when the only step is 10000. A rollout of the same type
 * by the operator ends the canary, and "canaries" then shows it as superseded.
 * A rollout decides the code of every actor of one type, those that exist and
 * those that are created later: CANDIDATE for SHARE of 10000 actors, chosen by
 * the shared deploy_route bucket of the actor's address, and STABLE for the
 * others. (`atto deploy` can choose by a constructor argument instead.) Its GENERATION is 0 before the first. It holds both images until the
 * next rollout of that type names others. A candidate with other state fields
 * is refused with ROLLBACK_UNAVAILABLE for a share below 10000 unless the way
 * back exists too. "progress" counts the live actors of the type: on the code
 * the rollout gives them, still on their way, stopped by a failed migration,
 * and moved elsewhere by a publish or rollback of their own.
 * GENERATION is otherwise the actor's generation as the operator last saw it; anything
 * else is refused, so two operators cannot overwrite each other. A refusal is
 * "error CODE NAME" and changes nothing. The codes are those of
 * AttoDeployStatusV1. "ok" means that the change is recorded; "actors" shows
 * when the actor has taken it up. */
enum {
    ATTO_UPGRADE_OK = 0,
    ATTO_UPGRADE_INVALID_ARTIFACT = 1,
    ATTO_UPGRADE_INCOMPATIBLE = 2,
    ATTO_UPGRADE_STALE_GENERATION = 3,
    ATTO_UPGRADE_BUSY = 4,
    ATTO_UPGRADE_BAD_MEMBER = 6,
    ATTO_UPGRADE_INVALID_ARGUMENT = 7,
    ATTO_UPGRADE_RESOURCE_LIMIT = 8,
    ATTO_UPGRADE_ROLLBACK_UNAVAILABLE = 9
};
#ifdef __cplusplus
}
static_assert(sizeof(AttoSourceMailCodeV1) == ATTO_SOURCE_MAIL_CODE_FIRST, "mail actor code ABI");
static_assert(sizeof(AttoSourceMailContractV1) == 56 && sizeof(AttoSourceMailFieldV1) == 56 && sizeof(AttoSourceMailMigrationV1) == 56 &&
                  sizeof(AttoSourceMailSchemaV1) == 40, "mail actor contract ABI");
#else
_Static_assert(sizeof(AttoSourceMailCodeV1) == ATTO_SOURCE_MAIL_CODE_FIRST, "mail actor code ABI");
_Static_assert(sizeof(AttoSourceMailContractV1) == 56 && sizeof(AttoSourceMailFieldV1) == 56 && sizeof(AttoSourceMailMigrationV1) == 56 &&
                  sizeof(AttoSourceMailSchemaV1) == 40, "mail actor contract ABI");
#endif
#endif
