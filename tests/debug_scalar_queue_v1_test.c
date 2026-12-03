#include "DebugScalarQueueV1.h"
#include <assert.h>
#include <stdio.h>
#include <pthread.h>

static const AttoDbgRecord A = {UINT64_MAX, 0, ATTO_DBG_INT};
static const AttoDbgRecord B = {1, 1, ATTO_DBG_BOOL};
static const AttoDbgRecord M = {0, 0, ATTO_DBG_LOCATION};
static unsigned long traces, transitions;
static void equal(AttoDbgRecord a, AttoDbgRecord b) {
    assert(a.bits == b.bits && a.site == b.site && a.kind == b.kind);
}
/* Replay every length-six operation word against independent FIFO model.
 * Actions: int, bool, marker, unauthorized, bad site, poll, close. */
static void replay(unsigned word, unsigned cap, bool enabled) {
    AttoDbgQueue q; assert(atto_dbg_init(&q, cap, 2, enabled));
    AttoDbgRecord model[2]; unsigned n = 0; bool closed = false;
    for (unsigned step = 0; step < 6; ++step) {
        unsigned op = word % 7; word /= 7; ++transitions;
        AttoDbgResult expected, actual;
        AttoDbgRecord out = {123, 123, 123};
        if (op == 5) {
            expected = closed ? ATTO_DBG_CLOSED : n ? ATTO_DBG_OK : ATTO_DBG_DROP;
            actual = atto_dbg_poll(&q, &out); assert(actual == expected);
            if (expected == ATTO_DBG_OK) { equal(out, model[0]); if (n == 2) model[0] = model[1]; --n; }
            else equal(out, (AttoDbgRecord){123,123,123});
        } else if (op == 6) {
            assert(atto_dbg_close(&q) == ATTO_DBG_OK); closed = true; n = 0;
        } else {
            AttoDbgRecord r = op == 1 ? B : op == 2 ? M : A;
            if (op == 4) r.site = 2;
            expected = op == 3 ? ATTO_DBG_DROP : closed ? ATTO_DBG_CLOSED : op == 4 ? ATTO_DBG_INVALID : enabled && n < cap ? ATTO_DBG_OK : ATTO_DBG_DROP;
            actual = atto_dbg_offer(&q, op != 3, r); assert(actual == expected);
            if (actual == ATTO_DBG_OK) model[n++] = r;
        }
        assert(q.size == n && q.closed == closed && q.size <= cap);
        for (unsigned i = 0; i < ATTO_DBG_CAPACITY; ++i) {
            bool live = false;
            for (unsigned j = 0; j < n; ++j) if ((q.head + j) % cap == i) { live = true; equal((AttoDbgRecord){q.bits[i], q.sites[i], q.kinds[i]}, model[j]); }
            if (!live) assert(q.bits[i] == 0 && q.sites[i] == 0 && q.kinds[i] == 0);
        }
    }
    ++traces;
}
static void *producer(void *arg) {
    AttoDbgQueue *q = arg;
    for (unsigned i=0; i<20000; ++i) {
        AttoDbgResult r = atto_dbg_offer(q, true, A);
        assert(r == ATTO_DBG_OK || r == ATTO_DBG_BUSY || r == ATTO_DBG_DROP || r == ATTO_DBG_CLOSED);
    }
    return NULL;
}
int main(void) {
    AttoDbgQueue q; AttoDbgRecord out;
    assert(!atto_dbg_init(&q, 0, 1, true)); assert(!atto_dbg_init(&q, 257, 1, true));
    assert(!atto_dbg_init(&q, 1, 0, true)); assert(!atto_dbg_init(&q, 1, 65537, true));
    assert(atto_dbg_init(&q, 256, 65536, true));
    for (uint32_t i=0;i<256;++i) assert(atto_dbg_offer(&q,true,(AttoDbgRecord){UINT64_MAX-i,65535,ATTO_DBG_INT})==ATTO_DBG_OK);
    assert(atto_dbg_offer(&q,true,A)==ATTO_DBG_DROP);
    assert(atto_dbg_offer(&q,true,(AttoDbgRecord){0,65536,ATTO_DBG_INT})==ATTO_DBG_INVALID);
    for (uint32_t i=0;i<256;++i) { assert(atto_dbg_poll(&q,&out)==ATTO_DBG_OK); equal(out,(AttoDbgRecord){UINT64_MAX-i,65535,ATTO_DBG_INT}); }
    assert(atto_dbg_poll(&q,&out)==ATTO_DBG_DROP);
    assert(atto_dbg_offer(&q, true, (AttoDbgRecord){2,0,ATTO_DBG_BOOL}) == ATTO_DBG_INVALID);
    assert(atto_dbg_offer(&q, true, (AttoDbgRecord){1,0,ATTO_DBG_LOCATION}) == ATTO_DBG_INVALID);
    assert(atto_dbg_offer(&q, true, (AttoDbgRecord){0,0,255}) == ATTO_DBG_INVALID);
    atomic_store(&q.locked,true);
    assert(atto_dbg_offer(&q,true,A)==ATTO_DBG_BUSY); assert(atto_dbg_poll(&q,&out)==ATTO_DBG_BUSY); assert(atto_dbg_close(&q)==ATTO_DBG_BUSY);
    atomic_store(&q.locked,false);
    pthread_t a,b; assert(!pthread_create(&a,NULL,producer,&q)); assert(!pthread_create(&b,NULL,producer,&q));
    for(unsigned i=0;i<20000;++i) { AttoDbgResult r=atto_dbg_poll(&q,&out); if(r==ATTO_DBG_OK)equal(out,A); else assert(r==ATTO_DBG_BUSY || r==ATTO_DBG_DROP); }
    while(atto_dbg_close(&q)==ATTO_DBG_BUSY) {}
    assert(!pthread_join(a,NULL)); assert(!pthread_join(b,NULL));
    assert(atto_dbg_offer(&q,true,A)==ATTO_DBG_CLOSED); assert(atto_dbg_poll(&q,&out)==ATTO_DBG_CLOSED);
    for (unsigned i=0;i<256;++i) assert(q.bits[i]==0 && q.sites[i]==0 && q.kinds[i]==0);
    for (unsigned cap=1;cap<=2;++cap) for (unsigned enabled=0;enabled<=1;++enabled) for(unsigned w=0;w<117649;++w) replay(w,cap,enabled!=0);
    printf("native debug queue: %lu traces, %lu transitions; concurrency and scrub PASS\n", traces, transitions);
}
