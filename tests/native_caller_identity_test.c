#include "NativeCallerIdentity.h"
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#define CHECK(x) do { if (!(x)) abort(); } while (0)
enum { THREADS=8, ROUNDS=128 };
static uint64_t ids[THREADS*ROUNDS];
static uint64_t owner;
static void* worker(void* raw) {
    size_t i=*(size_t*)raw;
    CHECK(!ores_native_caller_identity_matches(owner));
    CHECK(!ores_native_caller_identity_matches(0));
    CHECK(ores_caller_identity_local==0);
    uint64_t id=ores_native_caller_identity_bind();
    CHECK(id && id!=owner && ores_native_caller_identity_matches(id));
    CHECK(ores_native_caller_identity_bind()==id);
    ids[i]=id;
    return NULL;
}
static void* exhausted(void* raw) {
    uint64_t* out=raw;
    *out=ores_native_caller_identity_bind();
    CHECK(ores_native_caller_identity_bind()==*out);
    CHECK(!ores_native_caller_identity_matches(owner));
    return NULL;
}
int main(void) {
    owner=ores_native_caller_identity_bind(); CHECK(owner==1);
    CHECK(ores_native_caller_identity_matches(owner));
    for(size_t r=0;r<ROUNDS;r++) {
        pthread_t threads[THREADS]; size_t indexes[THREADS];
        for(size_t j=0;j<THREADS;j++) { indexes[j]=r*THREADS+j; CHECK(!pthread_create(&threads[j],NULL,worker,&indexes[j])); }
        for(size_t j=0;j<THREADS;j++) CHECK(!pthread_join(threads[j],NULL));
    }
    for(size_t i=0;i<THREADS*ROUNDS;i++) for(size_t j=0;j<i;j++) CHECK(ids[i]!=ids[j]);
    /* Isolated test only: skip unused values, never rewind the issuer. */
    atomic_store_explicit(&ores_caller_identity_next,UINT64_MAX-1,memory_order_relaxed);
    uint64_t last=0, denied=UINT64_MAX; pthread_t t;
    CHECK(!pthread_create(&t,NULL,exhausted,&last)); CHECK(!pthread_join(t,NULL)); CHECK(last==UINT64_MAX-1);
    CHECK(!pthread_create(&t,NULL,exhausted,&denied)); CHECK(!pthread_join(t,NULL)); CHECK(denied==0);
    CHECK(ores_native_caller_identity_matches(owner)); CHECK(ores_native_caller_identity_bind()==owner);
    puts("CALLER_IDENTITY_PASS 1024 distinct lifetimes; exhaustion and zero identity checked");
}
