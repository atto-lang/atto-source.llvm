#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
extern int64_t atto_guest_main(void);
_Noreturn void atto_panic(int32_t n){exit(n+100);}
static volatile unsigned active;
static volatile uint64_t hooks[5];
#if defined(MEASURE_ALLOC)
extern void *__real_malloc(size_t);
extern void *__real_calloc(size_t,size_t);
extern void *__real_realloc(void*,size_t);
extern void *__real_aligned_alloc(size_t,size_t);
extern void __real_free(void*);
void *__wrap_malloc(size_t n){if(active)hooks[0]++;return __real_malloc(n);}
void *__wrap_calloc(size_t n,size_t k){if(active)hooks[1]++;return __real_calloc(n,k);}
void *__wrap_realloc(void*p,size_t n){if(active)hooks[2]++;return __real_realloc(p,n);}
void *__wrap_aligned_alloc(size_t a,size_t n){if(active)hooks[3]++;return __real_aligned_alloc(a,n);}
void __wrap_free(void*p){if(active)hooks[4]++;__real_free(p);}
#endif
#ifndef CONTROL
#define CONTROL 0
#endif
int main(void){
  uint64_t sum=0;
  for(unsigned i=0;i<CALLS;i++){
    active=1;
    int64_t value=atto_guest_main();
    active=0;
    if(value!=42)return 1;
    sum+=(uint64_t)value;
  }
  if(CONTROL){
    for(unsigned i=0;i<5;i++)if(hooks[i]!=(uint64_t)(i+1==CONTROL))return 4;
  }
  if(hooks[0]||hooks[1]||hooks[2]||hooks[3]||hooks[4]){
    fprintf(stderr,"CONTEXTUAL_ALLOC_DETECTED malloc=%llu calloc=%llu realloc=%llu aligned_alloc=%llu free=%llu\n",(unsigned long long)hooks[0],(unsigned long long)hooks[1],(unsigned long long)hooks[2],(unsigned long long)hooks[3],(unsigned long long)hooks[4]);return 3;
  }
  printf("CONTEXTUAL_NATIVE_RECEIPT calls=%u checksum=%llu alloc=0 free=0\n",(unsigned)CALLS,(unsigned long long)sum);
  return 0;
}
