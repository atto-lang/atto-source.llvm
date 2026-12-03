#ifndef ATTO_DEBUG_IMAGE_PORT_V1_H
#define ATTO_DEBUG_IMAGE_PORT_V1_H
#include "DebugScalarQueueV1.h"
#define ATTO_DBG_IMAGE_SITES 32u
#define ATTO_DBG_PATH_BYTES 128u
#define ATTO_DBG_EXPRESSION_BYTES 512u
/* Trusted host input, never a guest ABI. Strings must be NUL terminated. */
typedef struct {
    uint32_t line, column;
    uint8_t kind;
    char path[ATTO_DBG_PATH_BYTES];
    char expression[ATTO_DBG_EXPRESSION_BYTES];
} AttoDbgSite;
typedef struct {
    uint64_t image_epoch;
    AttoDbgRecord record;
    AttoDbgSite site;
} AttoDbgDetached;
/* Fresh storage only; host must quiesce all calls before freeing it.
 * Never expose this address, epoch, or authorization flag to guest code. */
typedef struct {
    atomic_bool locked;
    AttoDbgQueue queue;
    uint64_t image_epoch;
    uint32_t count;
    AttoDbgSite sites[ATTO_DBG_IMAGE_SITES];
    bool closed;
} AttoDbgImagePort;
bool atto_dbg_image_init(AttoDbgImagePort *p, uint64_t epoch, uint32_t capacity,
                         const AttoDbgSite *sites, uint32_t count, bool enabled);
AttoDbgResult atto_dbg_image_offer(AttoDbgImagePort *p, uint64_t epoch,
                                   bool authorized, AttoDbgRecord record);
/* Single ordered host consumer; out must be independent host storage. */
AttoDbgResult atto_dbg_image_poll(AttoDbgImagePort *p, AttoDbgDetached *out);
/* BUSY requires host retry; OK scrubs queued records and source metadata. */
AttoDbgResult atto_dbg_image_close(AttoDbgImagePort *p);
#endif
