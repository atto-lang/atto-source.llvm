#include "oreslang/runtime/SourceContinuationImageV1.h"
#include <dlfcn.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
static atomic_int live;
static unsigned releases;
int atto_test_lease_live(void) { return atomic_load(&live); }
static void release(void* handle) {
    CHECK(atomic_exchange(&live,0)==1);
    CHECK(dlclose(handle)==0);
    ++releases;
}
static int run(const char* path,const char* symbol,int argc,char** argv,uint32_t cap) {
    void* handle=dlopen(path,RTLD_NOW|RTLD_LOCAL); CHECK(handle);
    OresSourceContinuationStep step=NULL;
    if (symbol) {
        (void)dlerror(); void* raw=dlsym(handle,symbol);
        CHECK(!dlerror() && raw && sizeof raw==sizeof step);
        memcpy(&step,&raw,sizeof step);
    }
    CHECK(atomic_exchange(&live,1)==0);
    unsigned before=releases;
    const int status=oreslang_source_continuation_run_leased_v1(
        argc,argv,cap,ORES_SOURCE_CONT_TIMERS,step,handle,release);
    CHECK(!atomic_load(&live) && releases==before+1);
    return status;
}
int main(int argc,char** argv) {
    CHECK(argc==2);
    char* threaded[]={"host","--carriers=2",NULL};
    char* caller[]={"host","--single-threaded",NULL};
    char* invalid[]={"host","--invalid",NULL};
    for(unsigned i=0;i<8;++i) {
        CHECK(run(argv[1],"atto_test_step",2,threaded,1)==42);
        CHECK(run(argv[1],"atto_test_step",2,caller,1)==42);
        CHECK(run(argv[1],"atto_test_failure",2,threaded,1)==125);
        CHECK(run(argv[1],"atto_test_step",2,invalid,1)==64);
        CHECK(run(argv[1],"atto_test_step",2,threaded,65)==125);
        CHECK(run(argv[1],NULL,2,threaded,1)==125);
    }
    CHECK(oreslang_source_continuation_run_leased_v1(0,NULL,0,0,NULL,NULL,NULL)==125);
    CHECK(releases==48);
#ifdef ATTO_TEST_STANDIN
    puts("LEASE_WRAPPER_ONLY: 48 releases, scheduler stand-in PASS");
#else
    puts("LEASED_SOURCE_CONTINUATION_RUNTIME: 48 releases, real scheduler PASS");
#endif
    return 0;
}
