/* Who may put an image into this process: the signed images of atto-common-source
 * contracts/v1/hot-deploy/README.md. ECDSA on P-256 with SHA-256. */
#ifndef ATTO_DEPLOY_SIGNATURE_V1_H
#define ATTO_DEPLOY_SIGNATURE_V1_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ATTO_DEPLOY_SIGNATURE_HEX 128u
#define ATTO_DEPLOY_TRUSTED_KEYS_MAX 16u

typedef struct { size_t count; uint8_t keys[ATTO_DEPLOY_TRUSTED_KEYS_MAX][64]; } AttoDeployTrustV1;

/* Read a file with one `p256 KEY NAME` per line. 0: it cannot be read, others than
 * its owner can write it, a line is something else, a point is not on the curve, or there are no keys or too many.
 * `line` is then the line at fault, or 0. */
int atto_deploy_trust_read_v1(const char* path, AttoDeployTrustV1* out, size_t* line);
/* Whether one of the keys signed this image for this cohort. A signature is 128
 * lower-case hex digits; anything else is not one. */
int atto_deploy_signed_v1(const AttoDeployTrustV1* trust, const char* cohort, const uint8_t sha256[32], const char* signature);

#ifdef __cplusplus
}
#endif
#endif
