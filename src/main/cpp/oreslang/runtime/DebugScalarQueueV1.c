#include "DebugScalarQueueV1.h"

static bool enter(AttoDbgQueue *q) {
    bool expected = false;
    return atomic_compare_exchange_strong_explicit(&q->locked, &expected, true,
            memory_order_acquire, memory_order_relaxed);
}
static void leave(AttoDbgQueue *q) {
    atomic_store_explicit(&q->locked, false, memory_order_release);
}
static void clear(AttoDbgQueue *q, uint32_t i) {
    q->bits[i] = 0; q->sites[i] = 0; q->kinds[i] = 0;
}
bool atto_dbg_init(AttoDbgQueue *q, uint32_t capacity, uint32_t site_count, bool enabled) {
    if (!q || !capacity || capacity > ATTO_DBG_CAPACITY || !site_count || site_count > ATTO_DBG_SITE_LIMIT) return false;
    atomic_init(&q->locked, false);
    if (!atomic_is_lock_free(&q->locked)) return false;
    for (uint32_t i = 0; i < ATTO_DBG_CAPACITY; ++i) clear(q, i);
    q->capacity = capacity; q->site_count = site_count; q->head = 0; q->size = 0;
    q->enabled = enabled; q->closed = false;
    return true;
}
AttoDbgResult atto_dbg_offer(AttoDbgQueue *q, bool authorized, AttoDbgRecord r) {
    if (!q) return ATTO_DBG_INVALID;
    if (!authorized) return ATTO_DBG_DROP;
    if (!enter(q)) return ATTO_DBG_BUSY;
    AttoDbgResult result = ATTO_DBG_DROP;
    if (q->closed) result = ATTO_DBG_CLOSED;
    else if (r.site >= q->site_count ||
            (r.kind != ATTO_DBG_INT && r.kind != ATTO_DBG_BOOL && r.kind != ATTO_DBG_LOCATION) ||
            (r.kind == ATTO_DBG_BOOL && r.bits > 1) || (r.kind == ATTO_DBG_LOCATION && r.bits != 0)) result = ATTO_DBG_INVALID;
    else if (q->enabled && q->size < q->capacity) {
        uint32_t i = (q->head + q->size) % q->capacity;
        q->bits[i] = r.bits; q->sites[i] = r.site; q->kinds[i] = r.kind;
        ++q->size; result = ATTO_DBG_OK;
    }
    leave(q); return result;
}
AttoDbgResult atto_dbg_poll(AttoDbgQueue *q, AttoDbgRecord *out) {
    if (!q || !out) return ATTO_DBG_INVALID;
    if (!enter(q)) return ATTO_DBG_BUSY;
    AttoDbgResult result = ATTO_DBG_DROP;
    if (q->closed) result = ATTO_DBG_CLOSED;
    else if (q->size) {
        uint32_t i = q->head;
        *out = (AttoDbgRecord){q->bits[i], q->sites[i], q->kinds[i]};
        clear(q, i); q->head = (i + 1) % q->capacity; --q->size;
        result = ATTO_DBG_OK;
    }
    leave(q); return result;
}
AttoDbgResult atto_dbg_close(AttoDbgQueue *q) {
    if (!q) return ATTO_DBG_INVALID;
    if (!enter(q)) return ATTO_DBG_BUSY;
    q->closed = true; q->enabled = false;
    for (uint32_t i = 0; i < ATTO_DBG_CAPACITY; ++i) clear(q, i);
    q->size = 0; q->head = 0;
    leave(q); return ATTO_DBG_OK;
}
