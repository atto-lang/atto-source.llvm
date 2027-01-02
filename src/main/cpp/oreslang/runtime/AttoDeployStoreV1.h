#pragma once
/*
 * Files behind a deploy that survives a restart. Internal to
 * AttoDeployControlV1; hosts use atto_deploy_control_use_store_v1.
 *
 *   <cohort>.record   which image the cohort was promoted to (written atomically)
 *   <cohort>+<sha256>.record   an image that the cohort tries, or tried and still needs. Only for
 *                     members whose state outlives the process
 *   <sha256>.image    a copy of each image that is staged, current or recorded
 *   +image, +record   being written; ignored and overwritten after a crash
 *                     (cohort names cannot contain "+")
 *
 * One process at a time holds the directory. Functions return 1 on success.
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATTO_DEPLOY_STORE_TEXT 127

/* The operation that promoted an image. sequence 0: not known. */
typedef struct {
    uint64_t namespace_id, sequence, expected_epoch;
    char kind[16];   /* "promote" or "canary-start" */
} AttoDeployPromotedByV1;

typedef struct {
    char base[ATTO_DEPLOY_STORE_TEXT + 1];   /* the build the promoted image belongs on */
    char type[ATTO_DEPLOY_STORE_TEXT + 1];
    uint8_t sha[32];
    char signature[129];   /* "" if nobody had to sign the image */
    AttoDeployPromotedByV1 by;
    uint64_t starts;   /* starts with this image since the host last reported a good one */
} AttoDeployRecordV1;

/* The locked directory, -1 if unusable, -2 if another process holds it. */
int atto_deploy_store_open_v1(const char* directory);
/* 1: read. 0: there is none. -1: unreadable or malformed. */
int atto_deploy_store_read_v1(int dir, const char* cohort, AttoDeployRecordV1* out);
int atto_deploy_store_write_v1(int dir, const char* cohort, const AttoDeployRecordV1* record);
int atto_deploy_store_remove_v1(int dir, const char* cohort);
/* The name to read, write and remove the record of an image that a cohort tries. */
#define ATTO_DEPLOY_STORE_NAME 160
void atto_deploy_store_tried_v1(char out[ATTO_DEPLOY_STORE_NAME], const char* cohort, const uint8_t sha[32]);
/* The images that this cohort has such records of, at most `most`. Returns how many. */
size_t atto_deploy_store_list_tried_v1(int dir, const char* cohort, uint8_t (*out)[32], size_t most);
/* Copy `path` to `+image`, then keep it under its digest or discard it. The
 * caller verifies the digest in between. Copy returns 0 if `path` is not a
 * usable file and -1 if the store cannot be written. */
#define ATTO_DEPLOY_STORE_INCOMING "+image"
int atto_deploy_store_copy_v1(int dir, const char* path);
int atto_deploy_store_keep_v1(int dir, const uint8_t sha[32]);
void atto_deploy_store_discard_v1(int dir);
/* Delete every image that no record names and `in_use` does not claim. */
void atto_deploy_store_sweep_v1(int dir, int (*in_use)(void* context, const uint8_t sha[32]), void* context);

void atto_deploy_hex_v1(const uint8_t sha[32], char out[65]);
int atto_deploy_unhex_v1(const char* text, uint8_t out[32]);   /* exactly 64 lower-case digits */

#ifdef __cplusplus
}
#endif
