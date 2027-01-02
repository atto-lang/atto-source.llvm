/* HOST_ONLY: dedicated bounded arena lifecycle reference, not compiler output. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { unsigned start, cap, req; uint32_t gen; int live; } Extent;
typedef struct { unsigned start; uint32_t gen; } Receipt;
typedef struct { unsigned char data[256]; Extent e[4]; unsigned n, tail; uint32_t last; } Arena;
static unsigned size(unsigned c) { return 56+8*c; }
static Extent *find(Arena *a, Receipt r) {
    for(unsigned i=0;i<a->n;i++) if(a->e[i].start==r.start && a->e[i].gen==r.gen && a->e[i].live) return &a->e[i];
    return NULL;
}
static int alloc(Arena *a,unsigned req,Receipt *r) {
    if(req>16 || a->last==UINT32_MAX) return 0;
    unsigned best=a->n;
    for(unsigned i=0;i<a->n;i++) if(!a->e[i].live && a->e[i].cap>=req && (best==a->n || a->e[i].cap<a->e[best].cap)) best=i;
    if(best==a->n) {
        if(a->n==4 || size(req)>sizeof a->data-a->tail) return 0;
        a->e[a->n++]=(Extent){a->tail,req,0,0,0}; a->tail+=size(req);
    }
    Extent *e=&a->e[best]; memset(a->data+e->start,0,size(e->cap)); e->req=req;e->live=1;e->gen=++a->last;
    *r=(Receipt){e->start,e->gen};return 1;
}
static int close_extent(Arena *a,Receipt r) {
    Extent *e=find(a,r);if(!e)return 0;
    memset(a->data+e->start,0,size(e->cap));e->live=0;e->req=0;return 1;
}
static unsigned trim(Arena *a) {
    unsigned old=a->tail;while(a->n&&!a->e[a->n-1].live){a->tail=a->e[--a->n].start;}
    return old-a->tail;
}
static void invariant(const Arena *a) {
    unsigned end=8,live=0,free_bytes=0;
    for(unsigned i=0;i<a->n;i++){const Extent *e=&a->e[i];assert(e->start==end&&e->req<=e->cap&&e->gen&&e->gen<=a->last);end+=size(e->cap);
        if(e->live)live+=size(e->cap);else{free_bytes+=size(e->cap);for(unsigned j=e->start;j<end;j++)assert(a->data[j]==0);}}
    assert(end==a->tail&&end<=sizeof a->data&&live+free_bytes==a->tail-8);
}
int main(void){
    unsigned cases=0,cycles=0,denials=0;
    for(unsigned aclass=0;aclass<5;aclass++)for(unsigned bclass=0;bclass<5;bclass++){
        Arena a={.tail=8};Receipt x,y,z;assert(alloc(&a,aclass,&x)&&alloc(&a,bclass,&y));
        unsigned off=y.start; memset(a.data+off,0xa5,size(bclass));
        assert(close_extent(&a,y));assert(!find(&a,y));denials++;
        assert(alloc(&a,0,&z)&&z.start==off&&z.gen>y.gen);assert(!find(&a,y));denials++;
        assert(close_extent(&a,z));assert(trim(&a)==size(bclass));invariant(&a);
        for(unsigned i=0;i<1024;i++){assert(alloc(&a,bclass,&z)&&z.start==off&&z.gen>y.gen);assert(!find(&a,y));denials++;
            for(unsigned j=off;j<off+size(bclass);j++)assert(!a.data[j]);
            memset(a.data+off,0x5a,size(bclass));assert(close_extent(&a,z));assert(trim(&a)==size(bclass));invariant(&a);cycles++;}
        assert(close_extent(&a,x));assert(trim(&a)==size(aclass));assert(a.tail==8);a.last=UINT32_MAX;assert(!alloc(&a,0,&z));denials++;invariant(&a);cases++;
    }
    printf("PASS cases=%u cycles=%u stale_or_exhausted_denials=%u\n",cases,cycles,denials);
}
