#include "DebugImagePortV1.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static const AttoDbgSite initial[] = {
    {2,3,ATTO_DBG_INT,"pkg/main.atto","21 * 2"},
    {3,4,ATTO_DBG_BOOL,"pkg/main.atto","true"},
    {4,5,ATTO_DBG_LOCATION,"pkg/main.atto",""}
};
static const AttoDbgRecord integer = {UINT64_MAX,0,ATTO_DBG_INT};
static void detached(const AttoDbgDetached *d, uint64_t epoch) {
    assert(d->image_epoch == epoch && d->record.bits == UINT64_MAX);
    assert(d->record.kind == ATTO_DBG_INT && d->record.site == 0);
    assert(d->site.line == 2 && d->site.column == 3 && d->site.kind == ATTO_DBG_INT);
    assert(strcmp(d->site.path,"pkg/main.atto") == 0 && strcmp(d->site.expression,"21 * 2") == 0);
}
static void cleared(const AttoDbgImagePort *p) {
    assert(p->closed && !p->count && !p->image_epoch && !p->queue.size);
    for (size_t i=0;i<sizeof p->sites;++i) assert(((const unsigned char *)p->sites)[i]==0);
    for (unsigned i=0;i<ATTO_DBG_CAPACITY;++i) assert(!p->queue.bits[i] && !p->queue.sites[i] && !p->queue.kinds[i]);
}
static void *producer(void *arg) {
    AttoDbgImagePort *p=arg;
    for(unsigned i=0;i<10000;++i) {
        AttoDbgResult r=atto_dbg_image_offer(p,1,true,integer);
        assert(r==ATTO_DBG_OK || r==ATTO_DBG_DROP || r==ATTO_DBG_BUSY || r==ATTO_DBG_CLOSED);
    }
    return NULL;
}
int main(void) {
    AttoDbgImagePort p, next; AttoDbgDetached out, saved;
    AttoDbgSite site = initial[0];
    assert(!atto_dbg_image_init(&p,0,1,initial,3,true));
    assert(!atto_dbg_image_init(&p,1,0,initial,3,true));
    assert(!atto_dbg_image_init(&p,1,1,initial,33,true));
    assert(!atto_dbg_image_init(&p,1,1,initial,0,true));
    const char *badpaths[]={"/x","../x","a/../x","a//x","x/","a\\x","a/./x","C:x",""};
    for(unsigned i=0;i<sizeof badpaths/sizeof *badpaths;++i) { site=initial[0]; strcpy(site.path,badpaths[i]); assert(!atto_dbg_image_init(&p,1,1,&site,1,true)); }
    site=initial[0]; memset(site.path,'x',sizeof site.path); assert(!atto_dbg_image_init(&p,1,1,&site,1,true));
    site=initial[0]; memset(site.expression,'x',sizeof site.expression); assert(!atto_dbg_image_init(&p,1,1,&site,1,true));
    site=initial[0]; site.expression[0]='\n'; assert(!atto_dbg_image_init(&p,1,1,&site,1,true));
    site=initial[0]; site.kind=ATTO_DBG_LOCATION; assert(!atto_dbg_image_init(&p,1,1,&site,1,true));
    site=initial[0]; site.line=0; assert(!atto_dbg_image_init(&p,1,1,&site,1,true));
    site=initial[0]; site.column=0; assert(!atto_dbg_image_init(&p,1,1,&site,1,true));
    site=initial[0]; site.kind=255; assert(!atto_dbg_image_init(&p,1,1,&site,1,true));
    AttoDbgSite copy[3]; memcpy(copy,initial,sizeof copy);
    assert(atto_dbg_image_init(&p,1,2,copy,3,true));
    memset(copy,0,sizeof copy); /* original metadata can retire immediately */
    assert(atto_dbg_image_offer(&p,2,true,integer)==ATTO_DBG_INVALID);
    assert(atto_dbg_image_offer(&p,1,false,integer)==ATTO_DBG_DROP);
    assert(atto_dbg_image_offer(&p,1,true,(AttoDbgRecord){1,0,ATTO_DBG_BOOL})==ATTO_DBG_INVALID);
    assert(atto_dbg_image_offer(&p,1,true,(AttoDbgRecord){1,3,ATTO_DBG_INT})==ATTO_DBG_INVALID);
    assert(atto_dbg_image_offer(&p,1,true,integer)==ATTO_DBG_OK);
    assert(atto_dbg_image_offer(&p,1,true,(AttoDbgRecord){1,1,ATTO_DBG_BOOL})==ATTO_DBG_OK);
    assert(atto_dbg_image_offer(&p,1,true,integer)==ATTO_DBG_DROP);
    assert(atto_dbg_image_poll(&p,&saved)==ATTO_DBG_OK); detached(&saved,1);
    assert(atto_dbg_image_offer(&p,1,true,(AttoDbgRecord){0,2,ATTO_DBG_LOCATION})==ATTO_DBG_OK);
    assert(atto_dbg_image_close(&p)==ATTO_DBG_OK); cleared(&p);
    assert(atto_dbg_image_poll(&p,&out)==ATTO_DBG_CLOSED); detached(&saved,1);
    assert(atto_dbg_image_offer(&p,1,true,integer)==ATTO_DBG_CLOSED);
    assert(atto_dbg_image_init(&next,2,1,initial,3,true));
    assert(atto_dbg_image_offer(&next,1,true,integer)==ATTO_DBG_INVALID);
    assert(atto_dbg_image_offer(&next,2,true,integer)==ATTO_DBG_OK);
    assert(atto_dbg_image_poll(&next,&out)==ATTO_DBG_OK); detached(&out,2); detached(&saved,1);
    assert(atto_dbg_image_close(&next)==ATTO_DBG_OK); cleared(&next);
    /* Concurrent close/detachment race; each initialized port is fresh storage. */
    for(unsigned trial=0;trial<50;++trial) {
        AttoDbgImagePort race; assert(atto_dbg_image_init(&race,1,8,initial,3,true));
        pthread_t a,b; assert(!pthread_create(&a,NULL,producer,&race)); assert(!pthread_create(&b,NULL,producer,&race));
        for(unsigned i=0;i<100;++i) { AttoDbgResult r=atto_dbg_image_poll(&race,&out); if(r==ATTO_DBG_OK) detached(&out,1); else assert(r==ATTO_DBG_DROP || r==ATTO_DBG_BUSY); }
        while(atto_dbg_image_close(&race)==ATTO_DBG_BUSY) {}
        assert(!pthread_join(a,NULL)); assert(!pthread_join(b,NULL)); cleared(&race);
        assert(atto_dbg_image_offer(&race,1,true,integer)==ATTO_DBG_CLOSED);
    }
    printf("image port: metadata ownership, epoch, 50 close races, scrub PASS; size=%zu detached=%zu\n", sizeof(AttoDbgImagePort),sizeof(AttoDbgDetached));
}
