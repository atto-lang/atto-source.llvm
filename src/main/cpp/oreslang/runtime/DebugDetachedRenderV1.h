#ifndef ATTO_DEBUG_DETACHED_RENDER_V1_H
#define ATTO_DEBUG_DETACHED_RENDER_V1_H
#include "DebugImagePortV1.h"
#include <stddef.h>

/* Host consumer only, not a guest ABI. Render only an authorized, detached
 * immutable snapshot. No I/O or allocation. Caller owns nonoverlapping input,
 * output, and length storage; do not concurrently mutate the input.
 * Output includes one final LF, no NUL required. Failure leaves output and
 * length unchanged. This restricted ASCII profile never needs truncation. */
#define ATTO_DBG_RENDER_LIMIT 1198u
bool atto_dbg_render_detached(const AttoDbgDetached *record,
                              char *out, size_t capacity, size_t *length);
#endif
