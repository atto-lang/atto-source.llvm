/* HOST_ONLY: generation-fenced logical ownership transfer of native allocations. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { A=8, S=16, N=25000, AC=64, GC=128, PC=192 };
struct slot { void *ptr; size_t bytes, owner; uint64_t gen; int pinned; };
struct receipt { size_t slot, owner; uint64_t gen; };
static struct slot slots[S];
static size_t actor[A], group[2], process, allocations, releases, moved, rejected;
static pthread_mutex_t mu=PTHREAD_MUTEX_INITIALIZER;
static void lock(void){assert(!pthread_mutex_lock(&mu));}
static void unlock(void){assert(!pthread_mutex_unlock(&mu));}
static void verify(void){
    size_t a[A]={0},g[2]={0},p=0;
    for(size_t i=0;i<S;i++)if(slots[i].ptr){assert(slots[i].bytes&&slots[i].gen);a[slots[i].owner]+=slots[i].bytes;}else assert(!slots[i].bytes&&!slots[i].pinned);
    for(size_t i=0;i<A;i++){assert(a[i]==actor[i]&&a[i]<=AC);g[i%2]+=a[i];p+=a[i];}
    assert(g[0]==group[0]&&g[1]==group[1]&&g[0]<=GC&&g[1]<=GC&&p==process&&p<=PC);
}
static struct slot *resolve(struct receipt r){
    if(r.slot>=S||r.owner>=A)return NULL;
    struct slot *s=&slots[r.slot];return s->ptr&&s->owner==r.owner&&s->gen==r.gen?s:NULL;
}
static int allocate(size_t a,size_t n,struct receipt *out){
    lock();int ok=0;
    if(a<A&&n&&n<=AC-actor[a]&&n<=GC-group[a%2]&&n<=PC-process){
        for(size_t i=0;i<S;i++)if(!slots[i].ptr&&slots[i].gen<UINT64_MAX){
            void *p=malloc(n);if(!p)break;
            uint64_t gen=slots[i].gen+1;slots[i]=(struct slot){p,n,a,gen,0};
            actor[a]+=n;group[a%2]+=n;process+=n;allocations++;
            memset(p,0xa5,n);*out=(struct receipt){i,a,gen};ok=1;break;
        }
    }
    verify();unlock();return ok;
}
static int transfer(struct receipt old,size_t dst,struct receipt *out){
    lock();struct slot *s=resolve(old);int ok=0;
    if(s&&dst<A&&dst!=old.owner&&!s->pinned&&s->gen<UINT64_MAX){
        size_t n=s->bytes,src=old.owner;
        if(n<=AC-actor[dst]&&(src%2==dst%2||n<=GC-group[dst%2])){
            actor[src]-=n;actor[dst]+=n;
            if(src%2!=dst%2){group[src%2]-=n;group[dst%2]+=n;}
            s->owner=dst;s->gen++;*out=(struct receipt){old.slot,dst,s->gen};moved++;ok=1;
        }
    }
    if(!ok)rejected++;
    verify();unlock();return ok;
}
static int pin(struct receipt r,int value){lock();struct slot *s=resolve(r);int ok=s!=NULL;if(ok)s->pinned=value;verify();unlock();return ok;}
static int release(struct receipt r){
    lock();struct slot *s=resolve(r);int ok=s&&!s->pinned;
    if(ok){assert(((unsigned char*)s->ptr)[s->bytes-1]==0xa5);free(s->ptr);actor[r.owner]-=s->bytes;group[r.owner%2]-=s->bytes;process-=s->bytes;releases++;s->ptr=NULL;s->bytes=0;}
    verify();unlock();return ok;
}
static void *worker(void *arg){
    size_t a=*(size_t*)arg;
    for(size_t k=0;k<N;k++){
        struct receipt r,t;if(!allocate(a,1+k%32,&r))continue;
        assert(pin(r,1));assert(!transfer(r,(a+1)%A,&t));assert(!release(r));assert(pin(r,0));
        if(transfer(r,(a+1)%A,&t)){assert(!release(r));assert(!pin(r,1));assert(release(t));}
        else assert(release(r));
    }
    return NULL;
}
int main(void){
    struct receipt r,t,u;
    assert(allocate(0,32,&r));assert(transfer(r,2,&t));assert(!release(r));
    assert(transfer(t,1,&u));assert(!release(t));assert(release(u));
    /* Exhaustion is fail-closed, without rolling generation back on release. */
    slots[0].gen=UINT64_MAX-1;assert(allocate(0,1,&r));assert(r.slot==0&&r.gen==UINT64_MAX);
    assert(!transfer(r,1,&t));assert(release(r));assert(allocate(0,1,&t));assert(t.slot!=0);assert(!release(r));assert(release(t));
    pthread_t threads[A];size_t ids[A];
    for(size_t i=0;i<A;i++){ids[i]=i;assert(!pthread_create(&threads[i],NULL,worker,&ids[i]));}
    for(size_t i=0;i<A;i++)assert(!pthread_join(threads[i],NULL));
    verify();assert(process==0&&allocations==releases&&moved>=2&&rejected>0);
    printf("PASS attempts=%u allocations=%zu releases=%zu transfers=%zu denied_transfers=%zu live=%zu\n",A*N+3,allocations,releases,moved,rejected,process);
}
