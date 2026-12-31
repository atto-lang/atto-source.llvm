#ifndef ATTO_IMAGE_FILE_V1_H
#define ATTO_IMAGE_FILE_V1_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Read a regular file, compare its SHA-256, and load exactly the bytes that
 * were compared: changing the file at the path afterwards changes nothing.
 * Returns a dlopen handle, or NULL. */
void *atto_image_open_verified_v1(const char *path, const uint8_t sha256[32]);
#ifdef __cplusplus
}
#endif
#endif
