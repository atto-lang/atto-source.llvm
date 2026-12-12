/* Actual logical-frame ABI: deterministic startup failure and reclamation. */
#include "oreslang/runtime/NativeActorLogicalFramesV1.h"
#include <pthread.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#define CHECK(x) do { if (!(x)) abort(); } while (0)
void *__real_calloc(size_t,size_t);
void __real_free(void*);
int __real_pthread_mutex_init(pthread_mutex_t*,const pthread_mutexattr_t*);
int __real_pthread_mutex_destroy(pthread_mutex_t*);
static void *live[5];
static unsigned calls,fail_at,mutex_fail,initialized,destroyed;
void *__wrap_calloc(size_t n,size_t s){
    ++calls;if(calls==fail_at)return NULL;
    void *p=__real_calloc(n,s);CHECK(p);
    for(unsigned i=0;i<5;++i)if(!live[i]){live[i]=p;return p;}
    abort();
}
void __wrap_free(void *p){
    if(!p)return;
    for(unsigned i=0;i<5;++i)if(live[i]==p){live[i]=NULL;__real_free(p);return;}
    abort();
}
int __wrap_pthread_mutex_init(pthread_mutex_t *m,const pthread_mutexattr_t *a){
    if(mutex_fail)return EAGAIN;
    int r=__real_pthread_mutex_init(m,a);CHECK(!r);++initialized;return r;
}
int __wrap_pthread_mutex_destroy(pthread_mutex_t *m){++destroyed;return __real_pthread_mutex_destroy(m);}
static void empty(void){for(unsigned i=0;i<5;++i)CHECK(!live[i]);CHECK(initialized==destroyed);}
int main(void){
    unsigned histories=0;
    for(unsigned n=1;n<=8;++n)for(unsigned d=1;d<=8;++d)for(unsigned b=1;b<=8;++b){
        for(unsigned fail=1;fail<=6;++fail){
            calls=0;fail_at=fail;mutex_fail=fail==6;
            CHECK(!ores_logical_frames_v1_open(1,1,n,d,b));empty();
            CHECK(calls==(fail==1?1:5));
            calls=0;fail_at=0;mutex_fail=0;
            OresNativeActorLogicalFramesV1 *p=ores_logical_frames_v1_open(1,1,n,d,b);CHECK(p&&calls==5);
            OresLogicalTurnV1 t;OresLogicalFrameV1 f;uint8_t v=99;
            CHECK(ores_logical_frames_v1_begin(p,1,1,&t));CHECK(ores_logical_frames_v1_push(p,t,&f));
            CHECK(ores_logical_frames_v1_read(p,f,b-1,&v,1)&&v==0);
            CHECK(ores_logical_frames_v1_cancel(p,t));CHECK(ores_logical_frames_v1_close(p));empty();
            CHECK(calls==5);++histories;
        }
    }
    calls=0;
    CHECK(!ores_logical_frames_v1_open(1,1,65,1,1));CHECK(!ores_logical_frames_v1_open(1,1,1,257,1));
    CHECK(!ores_logical_frames_v1_open(1,1,1,1,1025));CHECK(!ores_logical_frames_v1_open(0,1,1,1,1));
    CHECK(!calls);empty();
    printf("STARTUP_ROLLBACK_PASS histories=%u invalid_geometry=4 mutex_balance=%u\n",histories,initialized);
}
