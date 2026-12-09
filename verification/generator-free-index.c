/* HOST_ONLY: fixed-size membership index, not a physical allocator. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define N 17
#define S 32
#define NONE (-1)
typedef struct { int cls, prev, next; } Node;
typedef struct { Node nodes[S]; int heads[N]; uint32_t bits; unsigned count; } Index;
static void init(Index *x) {
    memset(x,0,sizeof *x);
    for(int i=0;i<N;i++)x->heads[i]=NONE;
    for(int i=0;i<S;i++)x->nodes[i]=(Node){NONE,NONE,NONE};
}
static int insert(Index *x,int id,int cls) {
    if(id<0||id>=S||cls<0||cls>=N||x->nodes[id].cls!=NONE)return 0;
    int h=x->heads[cls];
    if(h!=NONE)x->nodes[h].prev=id;
    x->nodes[id]=(Node){cls,NONE,h};x->heads[cls]=id;x->bits|=UINT32_C(1)<<cls;x->count++;return 1;
}
static int remove_id(Index *x,int id) {
    if(id<0||id>=S||x->nodes[id].cls==NONE)return NONE;
    Node n=x->nodes[id];
    if(n.prev!=NONE)x->nodes[n.prev].next=n.next;else x->heads[n.cls]=n.next;
    if(n.next!=NONE)x->nodes[n.next].prev=n.prev;
    x->nodes[id]=(Node){NONE,NONE,NONE};
    if(x->heads[n.cls]==NONE)x->bits&=~(UINT32_C(1)<<n.cls);
    x->count--;return n.cls;
}
static int choose(const Index *x,int cls) {
    if(cls<0||cls>=N)return NONE;
    uint32_t bits=x->bits&(UINT32_MAX<<cls);
    return bits?x->heads[__builtin_ctz(bits)]:NONE;
}
static void audit(const Index *x) {
    uint32_t mask=0,seen=0;unsigned n=0;
    for(int c=0;c<N;c++){
        int p=NONE,i=x->heads[c];if(i!=NONE)mask|=UINT32_C(1)<<c;
        while(i!=NONE){assert(i>=0&&i<S);assert(!(seen&(UINT32_C(1)<<i)));seen|=UINT32_C(1)<<i;
            assert(x->nodes[i].cls==c&&x->nodes[i].prev==p);p=i;i=x->nodes[i].next;n++;}
    }
    for(int i=0;i<S;i++)assert((x->nodes[i].cls!=NONE)==!!(seen&(UINT32_C(1)<<i)));
    assert(n==x->count&&mask==x->bits);
}
int main(void) {
    Index x;init(&x);uint64_t masks=0,queries=0,churn=0,denials=0;
    for(uint32_t mask=0;mask<(UINT32_C(1)<<N);mask++){
        for(int i=0;i<N;i++)if(mask&(UINT32_C(1)<<i))assert(insert(&x,i,i));
        audit(&x);
        for(int r=0;r<N;r++){int e=NONE;for(int i=r;i<N;i++)if(mask&(UINT32_C(1)<<i)){e=i;break;}assert(choose(&x,r)==e);queries++;}
        for(int i=0;i<N;i++)if(mask&(UINT32_C(1)<<i))assert(remove_id(&x,i)==i);
        audit(&x);assert(x.count==0);masks++;
    }
    int classes[S];uint64_t stamps[S]={0};for(int i=0;i<S;i++)classes[i]=NONE;
    uint32_t seed=123456789;uint64_t clock=0;
    for(unsigned k=0;k<1000000;k++){
        seed=seed*1664525u+1013904223u;int id=(int)((seed>>16)%S),c=(int)((seed>>8)%N);
        switch(seed>>30){
        case 0: case 1: {
            int ok=classes[id]==NONE;assert(insert(&x,id,c)==ok);if(ok){classes[id]=c;stamps[id]=++clock;}else denials++;break;}
        case 2: {assert(remove_id(&x,id)==classes[id]);if(classes[id]==NONE)denials++;classes[id]=NONE;break;}
        default: {
            int best=NONE;for(int i=0;i<S;i++)if(classes[i]>=c&&(best==NONE||classes[i]<classes[best]||(classes[i]==classes[best]&&stamps[i]>stamps[best])))best=i;
            assert(choose(&x,c)==best);if(best!=NONE){assert(remove_id(&x,best)==classes[best]);classes[best]=NONE;}else denials++;queries++;break;}
        }
        audit(&x);churn++;
    }
    printf("PASS masks=%llu queries=%llu churn=%llu denials=%llu\n",(unsigned long long)masks,(unsigned long long)queries,(unsigned long long)churn,(unsigned long long)denials);
    return 0;
}
