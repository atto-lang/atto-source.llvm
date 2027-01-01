#ifndef ATTO_SOURCE_ENV_V1_H
#define ATTO_SOURCE_ENV_V1_H
#include "NativeSourceRootV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* The two operations under std.env and under constants that are read from the
 * environment (atto-spec language/file-module-const-v1.md). Neither fails and
 * neither waits, so any code of the program may call them. They read a copy made
 * when the program started, which holds only what --allow-env names. */
enum {
    ATTO_SOURCE_ENV_PRESENT = 0, /* also when its value is empty */
    ATTO_SOURCE_ENV_ABSENT = 1,
    ATTO_SOURCE_ENV_DENIED = 2, /* says nothing about whether it is set */
    ATTO_SOURCE_ENV_INVALID_NAME = 3
};
int32_t atto_source_env_state(int64_t name, int64_t *out_state);
/* The value, or the empty string in every state but PRESENT. */
int32_t atto_source_env_text(int64_t name, int64_t *out_text);
#ifdef __cplusplus
}
#endif
#endif
