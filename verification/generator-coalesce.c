/* HOST_ONLY: bounded scalar arena reference; not compiler output. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { unsigned start, bytes, req; uint32_t gen; } Extent;
typedef struct { uint64_t arena; unsigned start; uint32_t gen; } Receipt;
typedef struct { unsigned char data[512]; Extent e[4]; unsigned n, tail; uint32_t last; uint64_t id; } Arena;
static unsigned size(unsigned c) { return 56u+8u*c; }
static Extent *find(Arena *a,Receipt r) {
    if(r.arena!=a->id||!r.gen)return NULL;
    for(unsigned i=0;i<a->n;i++)if(a->e[i].start==r.start&&a->e[i].gen==r.gen&&a->e[i].req)return &a->e[i];
    return NULL;
}
static Receipt alloc(Arena *a,unsigned c) {
    assert(c<=16&&a->last<UINT32_MAX);unsigned n=size(c),k=a->n;
    for(unsigned i=0;i<a->n;i++)if(!a->e[i].req&&a->e[i].bytes>=n&&(k==a->n||a->e[i].bytes<a->e[k].bytes))k=i;
    if(k==a->n){if(a->n==4||n>sizeof a->data-a->tail)return (Receipt){0,0,0};a->e[a->n++]=(Extent){a->tail,n,0,0};a->tail+=n;}
    Extent old=a->e[k];if(old.bytes-n>=56&&a->n<4){memmove(a->e+k+2,a->e+k+1,(a->n-k-1)*sizeof(Extent));a->n++;a->e[k].bytes=n;a->e[k+1]=(Extent){old.start+n,old.bytes-n,0,0};}
    Extent *e=&a->e[k];memset(a->data+e->start,0,e->bytes);e->req=n;e->gen=++a->last;return (Receipt){a->id,e->start,e->gen};
}
static void close_extent(Arena *a,Receipt r){Extent *e=find(a,r);assert(e);memset(a->data+e->start,0,e->bytes);e->req=0;}
static unsigned coalesce(Arena *a){unsigned merges=0;for(unsigned i=0;i+1<a->n;){Extent *x=&a->e[i],*y=&a->e[i+1];if(!x->req&&!y->req&&x->bytes+y->bytes<=184){assert(x->start+x->bytes==y->start);x->bytes+=y->bytes;x->gen=0;memmove(y,y+1,(a->n-i-2)*sizeof(Extent));a->n--;merges++;}else i++;}return merges;}
static void check(Arena *a){unsigned end=8;for(unsigned i=0;i<a->n;i++){Extent *e=&a->e[i];assert(e->start==end&&e->bytes>=56&&e->bytes<=184&&e->bytes%8==0&&e->req<=e->bytes);end+=e->bytes;assert(end<=a->tail);if(!e->req)for(unsigned j=e->start;j<end;j++)assert(a->data[j]==0);}assert(end==a->tail);}
int main(void){unsigned cases=0,merged=0,split=0,denials=0;for(unsigned x=0;x<17;x++){for(unsigned y=0;y<17;y++){for(unsigned r=0;r<17;r++){
    Arena a={.tail=8,.id=1},b={.tail=8,.id=2};Receipt p=alloc(&a,x),q=alloc(&a,y),g=alloc(&a,0),foreign=alloc(&b,x);assert(p.gen&&q.gen&&g.gen);assert(!find(&a,foreign)&&!find(&b,p));denials+=2;
    memset(a.data+g.start,0x5a,56);close_extent(&a,p);close_extent(&a,q);unsigned total=size(x)+size(y),m=coalesce(&a);assert(m==(total<=184));merged+=m;check(&a);
    unsigned capacity=0;if(m&&total>=size(r))capacity=total;else if(!m){if(size(x)>=size(r))capacity=size(x);if(size(y)>=size(r)&&(!capacity||size(y)<capacity))capacity=size(y);}
    unsigned oldn=a.n;Receipt z=alloc(&a,r);if(capacity){assert(z.gen&&find(&a,z));unsigned want=(capacity-size(r)>=56&&oldn<4)?size(r):capacity;assert(find(&a,z)->bytes==want);split+=want!=capacity;}else if(z.gen)assert(z.start>=g.start+56);
    assert(!find(&a,p)&&!find(&a,q));denials+=2;for(unsigned j=g.start;j<g.start+56;j++)assert(a.data[j]==0x5a);check(&a);cases++;
}}}
printf("PASS cases=%u merges=%u splits=%u stale_or_foreign=%u\n",cases,merged,split,denials);}
