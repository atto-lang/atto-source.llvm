/* HOST_ONLY: serialized hierarchical logical payload admission, not Atto output. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum { ACTORS=8, GROUPS=2, N=50000, ACTOR_CAP=32, GROUP_CAP=64, PROCESS_CAP=96 };
static pthread_mutex_t mu=PTHREAD_MUTEX_INITIALIZER;
static size_t actor[ACTORS], group[GROUPS], process, successes, releases, denied, rolled_back;
static void verify(void) {
    size_t sum=0;
    for(size_t g=0;g<GROUPS;g++) {
        size_t s=0;
        for(size_t a=g;a<ACTORS;a+=GROUPS){assert(actor[a]<=ACTOR_CAP);s+=actor[a];}
        assert(s==group[g] && s<=GROUP_CAP);sum+=s;
    }
    assert(sum==process && process<=PROCESS_CAP);
}
static void *allocate(size_t a,size_t n,int inject) {
    size_t g=a%GROUPS; assert(pthread_mutex_lock(&mu)==0);
    void *p=NULL;
    if(n>ACTOR_CAP-actor[a] || n>GROUP_CAP-group[g] || n>PROCESS_CAP-process) denied++;
    else {
        p=inject?NULL:malloc(n);
        if(p){actor[a]+=n;group[g]+=n;process+=n;successes++;}
        else rolled_back++;
    }
    verify();assert(pthread_mutex_unlock(&mu)==0);return p;
}
static void release(size_t a,void *p,size_t n) {
    if(!p)return;
    size_t g=a%GROUPS;assert(pthread_mutex_lock(&mu)==0);
    assert(actor[a]>=n && group[g]>=n && process>=n);
    free(p);actor[a]-=n;group[g]-=n;process-=n;releases++;
    verify();assert(pthread_mutex_unlock(&mu)==0);
}
static void *worker(void *arg) {
    size_t a=*(size_t*)arg;
    for(size_t i=0;i<N;i++){
        size_t n=1+i%32;
        void *p=allocate(a,n,i%7==0);
        if(p){memset(p,0xA5,n);assert(((unsigned char*)p)[n-1]==0xA5);}
        release(a,p,n);
    }
    return NULL;
}
int main(void){
    void *a=allocate(0,32,0),*b=allocate(2,32,0),*c=allocate(1,32,0);
    assert(a&&b&&c);assert(!allocate(4,1,0));assert(!allocate(3,1,0));
    release(0,a,32);release(2,b,32);release(1,c,32);
    assert(!allocate(0,32,1));assert(process==0);
    pthread_t threads[ACTORS];size_t ids[ACTORS];
    for(size_t i=0;i<ACTORS;i++){ids[i]=i;assert(pthread_create(&threads[i],NULL,worker,&ids[i])==0);}
    for(size_t i=0;i<ACTORS;i++)assert(pthread_join(threads[i],NULL)==0);
    verify();assert(process==0 && successes==releases);
    assert(successes+denied+rolled_back==ACTORS*N+6);
    printf("PASS attempts=%u allocations=%zu releases=%zu denied=%zu rollback=%zu live=%zu\n",ACTORS*N+6,successes,releases,denied,rolled_back,process);
}
