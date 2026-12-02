#include "NativePeriodicRelease.h"
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <assert.h>
#include <string.h>
static uint64_t state=UINT64_C(0x824bea5436925c01);
static uint64_t rng(void){ state^=state<<13;state^=state>>7;state^=state<<17;return state; }
static uint64_t count=0, accepted=0, rejected=0;
static void test(uint64_t e,uint64_t p,uint64_t l,uint64_t n){
  const uint64_t M=INT64_MAX;
  const OresNativePeriodicRelease sentinel={UINT64_MAX,UINT64_MAX-1,UINT64_MAX-2};
  OresNativePeriodicRelease out=sentinel, expected=sentinel;
  int ok=0;
  if(e<=n && n<=M && p>0 && p<=M && l<M){
    // Determine the earliest eligible release using widened timestamps and independent search.
    unsigned __int128 index=(unsigned __int128)l+1;
    unsigned __int128 t=(unsigned __int128)e+index*p;
    if(t<=M && t+p<=n){
      index+=(n-t)/p;
      t=(unsigned __int128)e+index*p;
    }
    if(index<M && t<=M){ok=1;expected=(OresNativePeriodicRelease){(uint64_t)index,(uint64_t)t,(uint64_t)(index-l-1)};}
  }
  int actual=ores_native_periodic_next(e,p,l,n,&out);
  if(actual!=ok || out.index!=expected.index || out.release_ns!=expected.release_ns || out.skipped!=expected.skipped){fprintf(stderr,"mismatch e=%" PRIu64 " p=%" PRIu64 " last=%" PRIu64 " now=%" PRIu64 "\n",e,p,l,n);abort();}
  ++count; if(ok)++accepted;else ++rejected;
}
int main(void){
 const uint64_t M=INT64_MAX;
 const uint64_t b[]={0,1,2,3,4,7,8,15,16,31,32,65535,65536,M/2,M/2+1,M-2,M-1,M,M+1,UINT64_MAX};
 const size_t B=sizeof b/sizeof b[0];
 for(size_t i=0;i<B;i++)for(size_t j=0;j<B;j++)for(size_t k=0;k<B;k++)for(size_t m=0;m<B;m++)test(b[i],b[j],b[k],b[m]);
 for(uint64_t i=0;i<1000000;i++){
   uint64_t e=rng()&M,p=(rng()&M)|1,l=rng()&M,n=rng()&M;
   if(i%4==0){e%=1000;p%=65536;p|=1;l%=10000;n%=UINT64_C(1000000000);}
   if(i%4==1){e%=1000;p%=65536;p|=1;l%=10000;n=e+p*l+(rng()%p);}
   if(i%4==2){e%=1000;p%=65536;p|=1;l=(M-e)/p;n=M;}
   test(e,p,l,n);
 }
 assert(!ores_native_periodic_next(0,1,0,0,NULL));
 printf("cases=%" PRIu64 " accepted=%" PRIu64 " rejected=%" PRIu64 " null_control=pass\n",count,accepted,rejected);
}
