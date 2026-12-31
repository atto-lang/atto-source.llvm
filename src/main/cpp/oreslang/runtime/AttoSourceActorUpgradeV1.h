#ifndef ATTO_SOURCE_ACTOR_UPGRADE_V1_H
#define ATTO_SOURCE_ACTOR_UPGRADE_V1_H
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
 * Publishing an image to an actor changes which code its next turn starts
 * with. The actor keeps its address, mailbox, state and place under its
 * supervisor. A receive that is suspended finishes on the code it began with,
 * and a start or tear_down hook is never split between two images. on_start
 * does not run again. A later restart uses the code that is current then.
 *
 * An image is unloaded only on request and only when no actor and no
 * suspended frame uses it.
 *
 * Class and enum numbers belong to one compiled module. Every value that
 * crosses between actors is therefore written with the sender's layouts and
 * read with the receiver's; the contract says that both mean the same type. */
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

/* The operator speaks a line protocol on a stream socket that it hands to the
 * process as --actor-control-fd N. Holding that socket is the authority; the
 * guest never sees it. Requests:
 *   actors                              one "actor ..." line each, then ok
 *   images                              one "image ..." line each, then ok
 *   load SHA256 PATH                    ok image=N
 *   publish ACTOR IMAGE GENERATION      ok generation=N
 *   rollback ACTOR GENERATION           ok generation=N
 *   unload IMAGE                        ok
 *   rollout STABLE CANDIDATE SHARE SALT GENERATION TYPE
 *                                       ok generation=N
 *   rollouts                            one "rollout ..." line each, then ok
 * A rollout decides the code of every actor of one type, those that exist and
 * those that are created later: CANDIDATE for SHARE of 10000 actors, chosen by
 * the shared deploy_route bucket of the actor's address, and STABLE for the
 * others. Its GENERATION is 0 before the first. It holds both images until the
 * next rollout of that type names others.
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
static_assert(sizeof(AttoSourceMailContractV1) == 56, "mail actor contract ABI");
#else
_Static_assert(sizeof(AttoSourceMailContractV1) == 56, "mail actor contract ABI");
#endif
#endif
