#ifndef ATTO_IMAGE_FILE_V1_H
#define ATTO_IMAGE_FILE_V1_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The file side of actor images, in AttoActorDeployV1.c.
 *
 * Read a regular file, compare its SHA-256, and load exactly the bytes that
 * were compared: changing the file at the path afterwards changes nothing.
 * Returns a dlopen handle, or NULL. */
void *atto_image_open_verified_v1(const char *path, const uint8_t sha256[32]);
/* 1, or 0 if the file cannot be read or is larger than an image may be. */
int atto_file_sha256_v1(const char *path, uint8_t out[32]);
#ifdef __cplusplus
}
#endif
#endif
