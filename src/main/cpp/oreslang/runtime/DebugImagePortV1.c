#include "DebugImagePortV1.h"
#include <string.h>

static bool enter(AttoDbgImagePort *p) {
    bool expected = false;
    return atomic_compare_exchange_strong_explicit(&p->locked, &expected, true,
            memory_order_acquire, memory_order_relaxed);
}
static void leave(AttoDbgImagePort *p) {
    atomic_store_explicit(&p->locked, false, memory_order_release);
}
static bool path_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
}
static bool valid_path(const char *s) {
    const char *end = memchr(s, 0, ATTO_DBG_PATH_BYTES);
    if (!end || end == s) return false;
    const char *segment = s;
    for (const char *i = s; i <= end; ++i) {
        if (i == end || *i == '/') {
            size_t n = (size_t)(i - segment);
            if (!n || (n == 1 && segment[0] == '.') ||
                (n == 2 && segment[0] == '.' && segment[1] == '.')) return false;
            if (i != end) segment = i + 1;
        } else if (!path_char((unsigned char)*i)) return false;
    }
    return true;
}
static bool valid_site(const AttoDbgSite *s) {
    if (!s->line || !s->column || !valid_path(s->path)) return false;
    const char *end = memchr(s->expression, 0, ATTO_DBG_EXPRESSION_BYTES);
    if (!end) return false;
    if (s->kind == ATTO_DBG_LOCATION) return end == s->expression;
    if (s->kind != ATTO_DBG_INT && s->kind != ATTO_DBG_BOOL) return false;
    if (end == s->expression) return false;
    /* Defense in depth for already privacy-approved ASCII metadata. Not a
     * secret detector. Reject controls; producer cannot supply text. */
    for (const char *i = s->expression; i != end; ++i)
        if ((unsigned char)*i < 32 || (unsigned char)*i > 126) return false;
    return true;
}
bool atto_dbg_image_init(AttoDbgImagePort *p, uint64_t epoch, uint32_t capacity,
                         const AttoDbgSite *sites, uint32_t count, bool enabled) {
    if (!p || !epoch || !sites || !count || count > ATTO_DBG_IMAGE_SITES) return false;
    for (uint32_t i = 0; i < count; ++i) if (!valid_site(&sites[i])) return false;
    atomic_init(&p->locked, false);
    if (!atomic_is_lock_free(&p->locked) || !atto_dbg_init(&p->queue, capacity, count, enabled)) return false;
    memset(p->sites, 0, sizeof p->sites);
    for (uint32_t i = 0; i < count; ++i) {
        p->sites[i].line = sites[i].line;
        p->sites[i].column = sites[i].column;
        p->sites[i].kind = sites[i].kind;
        memcpy(p->sites[i].path, sites[i].path, strlen(sites[i].path));
        memcpy(p->sites[i].expression, sites[i].expression, strlen(sites[i].expression));
    }
    p->image_epoch = epoch; p->count = count; p->closed = false;
    return true;
}
AttoDbgResult atto_dbg_image_offer(AttoDbgImagePort *p, uint64_t epoch,
                                   bool authorized, AttoDbgRecord record) {
    if (!p) return ATTO_DBG_INVALID;
    if (!authorized) return ATTO_DBG_DROP;
    if (!enter(p)) return ATTO_DBG_BUSY;
    AttoDbgResult r;
    if (p->closed) r = ATTO_DBG_CLOSED;
    else if (epoch != p->image_epoch || record.site >= p->count ||
             record.kind != p->sites[record.site].kind) r = ATTO_DBG_INVALID;
    else r = atto_dbg_offer(&p->queue, true, record);
    leave(p); return r;
}
AttoDbgResult atto_dbg_image_poll(AttoDbgImagePort *p, AttoDbgDetached *out) {
    if (!p || !out) return ATTO_DBG_INVALID;
    if (!enter(p)) return ATTO_DBG_BUSY;
    AttoDbgResult r = ATTO_DBG_CLOSED;
    if (!p->closed) {
        AttoDbgRecord record;
        r = atto_dbg_poll(&p->queue, &record);
        if (r == ATTO_DBG_OK) {
            /* Copy metadata while image retirement is excluded. No pointer
             * or borrowed view survives the lock. */
            memset(out, 0, sizeof *out);
            out->image_epoch = p->image_epoch;
            out->record.bits = record.bits;
            out->record.site = record.site;
            out->record.kind = record.kind;
            out->site = p->sites[record.site];
        }
    }
    leave(p); return r;
}
AttoDbgResult atto_dbg_image_close(AttoDbgImagePort *p) {
    if (!p) return ATTO_DBG_INVALID;
    if (!enter(p)) return ATTO_DBG_BUSY;
    AttoDbgResult r = atto_dbg_close(&p->queue);
    if (r == ATTO_DBG_OK) {
        memset(p->sites, 0, sizeof p->sites);
        p->count = 0; p->image_epoch = 0; p->closed = true;
    }
    leave(p); return r;
}
