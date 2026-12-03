#ifndef ATTO_DEBUG_SCALAR_QUEUE_V1_H
#define ATTO_DEBUG_SCALAR_QUEUE_V1_H
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

#define ATTO_DBG_CAPACITY 256u
#define ATTO_DBG_SITE_LIMIT 65536u

typedef enum { ATTO_DBG_INT = 1, ATTO_DBG_BOOL = 2, ATTO_DBG_LOCATION = 3 } AttoDbgKind;
typedef enum { ATTO_DBG_OK, ATTO_DBG_DROP, ATTO_DBG_BUSY, ATTO_DBG_INVALID, ATTO_DBG_CLOSED } AttoDbgResult;
typedef struct { uint64_t bits; uint32_t site; uint8_t kind; } AttoDbgRecord;
/* Host-private storage, never a guest ABI. A single immutable code-image site
 * table must outlive this queue AND detached records. site is not a ref32.
 * Initialize only fresh storage, never copy or reinitialize a live queue. */
typedef struct {
    uint64_t bits[ATTO_DBG_CAPACITY];
    uint32_t sites[ATTO_DBG_CAPACITY];
    uint8_t kinds[ATTO_DBG_CAPACITY];
    atomic_bool locked;
    uint32_t capacity, site_count, head, size;
    bool enabled, closed;
} AttoDbgQueue;

bool atto_dbg_init(AttoDbgQueue *q, uint32_t capacity, uint32_t site_count, bool enabled);
AttoDbgResult atto_dbg_offer(AttoDbgQueue *q, bool authorized, AttoDbgRecord record);
/* out must be independent host-owned storage; only one ordered consumer. */
AttoDbgResult atto_dbg_poll(AttoDbgQueue *q, AttoDbgRecord *out);
/* BUSY means retry on the host before retirement. Never reopen after OK. */
AttoDbgResult atto_dbg_close(AttoDbgQueue *q);
#endif
