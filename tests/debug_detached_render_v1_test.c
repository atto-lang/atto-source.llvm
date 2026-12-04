#include "DebugDetachedRenderV1.h"
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

static AttoDbgDetached sample(void) {
    AttoDbgDetached d = {0};
    d.image_epoch=1; d.record.kind=ATTO_DBG_INT; d.site.kind=ATTO_DBG_INT;
    d.site.line=2; d.site.column=3;
    strcpy(d.site.path,"pkg/main.atto"); strcpy(d.site.expression,"x + 1");
    return d;
}
static void exact(const AttoDbgDetached *d, const char *expected) {
    char out[ATTO_DBG_RENDER_LIMIT+2], saved[sizeof out]; size_t n=777, k=strlen(expected);
    memset(out,0x5a,sizeof out); memcpy(saved,out,sizeof out);
    assert(!atto_dbg_render_detached(d,out,k-1,&n));
    assert(n==777 && !memcmp(out,saved,sizeof out));
    assert(atto_dbg_render_detached(d,out,k,&n));
    assert(n==k && !memcmp(out,expected,n));
    assert(!memcmp(out+n,saved+n,sizeof out-n));
}
static void denied(AttoDbgDetached d) {
    char out[ATTO_DBG_RENDER_LIMIT], saved[sizeof out]; size_t n=99;
    memset(out,0xa5,sizeof out); memcpy(saved,out,sizeof out);
    assert(!atto_dbg_render_detached(&d,out,sizeof out,&n));
    assert(n==99 && !memcmp(out,saved,sizeof out));
}
static bool emit_corpus;
static void integer(uint64_t bits) {
    AttoDbgDetached d=sample(); d.record.bits=bits;
    char expected[128];
    if (bits >> 63) snprintf(expected,sizeof expected,"[pkg/main.atto:2:3] x + 1 = -%" PRIu64 "\n",UINT64_C(0)-bits);
    else snprintf(expected,sizeof expected,"[pkg/main.atto:2:3] x + 1 = %" PRIu64 "\n",bits);
    exact(&d,expected);
    if (emit_corpus) {
        char out[ATTO_DBG_RENDER_LIMIT]; size_t n=0;
        assert(atto_dbg_render_detached(&d,out,sizeof out,&n));
        assert(fwrite(out,1,n,stdout)==n);
    }
}
int main(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && strcmp(argv[1],"--emit-corpus") != 0)) return 2;
    emit_corpus = argc == 2;
    const uint64_t edges[]={0,1,9,10,99,100,INT64_MAX,(uint64_t)INT64_MAX+1,UINT64_MAX,UINT64_MAX-1,UINT32_MAX,(uint64_t)UINT32_MAX+1};
    for(size_t i=0;i<sizeof edges/sizeof *edges;++i) integer(edges[i]);
    uint64_t x=UINT64_C(0x71e29009f3bcd541);
    for(unsigned i=0;i<100000;++i) { x^=x<<13; x^=x>>7; x^=x<<17; integer(x); }
    if (emit_corpus) return fflush(stdout) == 0 ? 0 : 1;
    AttoDbgDetached d=sample(); d.record.kind=d.site.kind=ATTO_DBG_BOOL;
    exact(&d,"[pkg/main.atto:2:3] x + 1 = false\n"); d.record.bits=1;
    exact(&d,"[pkg/main.atto:2:3] x + 1 = true\n"); d.record.bits=2; denied(d);
    d=sample(); d.record.kind=d.site.kind=ATTO_DBG_LOCATION; d.site.expression[0]=0;
    exact(&d,"[pkg/main.atto:2:3]\n"); d.record.bits=1; denied(d); d.record.bits=0; strcpy(d.site.expression,"x"); denied(d);
    d=sample(); strcpy(d.site.expression,"a\\b"); exact(&d,"[pkg/main.atto:2:3] a\\\\b = 0\n");
    d=sample(); memset(d.site.path,'p',127); d.site.path[127]=0;
    memset(d.site.expression,'\\',511); d.site.expression[511]=0;
    d.site.line=d.site.column=UINT32_MAX; d.record.bits=UINT64_C(1)<<63;
    char out[ATTO_DBG_RENDER_LIMIT+1]; size_t n=0;
    memset(out,'!',sizeof out);
    assert(atto_dbg_render_detached(&d,out,ATTO_DBG_RENDER_LIMIT,&n));
    assert(n==ATTO_DBG_RENDER_LIMIT && out[n-1]=='\n' && out[n]=='!');
    out[n]=0; exact(&d,out);
    d=sample(); d.image_epoch=0; denied(d); d=sample(); d.record.site=32; denied(d);
    d=sample(); d.site.line=0; denied(d); d=sample(); d.site.column=0; denied(d);
    d=sample(); d.site.kind=ATTO_DBG_BOOL; denied(d); d=sample(); d.record.kind=d.site.kind=255; denied(d);
    d=sample(); d.site.expression[0]=0; denied(d); d=sample(); memset(d.site.expression,'x',sizeof d.site.expression); denied(d);
    d=sample(); memset(d.site.path,'x',sizeof d.site.path); denied(d);
    const char *bad[]={"","/x","x/","a//b","a/../b","a/./b","C:x","a\\b","a\nb"};
    for(size_t i=0;i<sizeof bad/sizeof *bad;++i) { d=sample(); strcpy(d.site.path,bad[i]); denied(d); }
    for(unsigned i=1;i<=255;++i) if(i<32 || i>126) { d=sample(); d.site.expression[0]=(char)i; denied(d); }
    printf("detached render: 100012 integer vectors, exact bounds, invalid metadata and output atomicity PASS\n");
}
