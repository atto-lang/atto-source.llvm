/* HOST_ONLY: exact generator size-class planning; no allocator or handles. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define CLASSES 17u
static unsigned rank_head(uint32_t used,unsigned c){
    if(c>=CLASSES||!(used&(1u<<c)))return CLASSES;
    unsigned rank=0;
    for(unsigned j=0;j<c;j++)rank+=(used>>j)&1u;
    return rank;
}
int main(void){
    uint64_t masks=0,heads=0,layouts=0,pairs=0,saved=0;
    for(uint32_t mask=0;mask<(1u<<CLASSES);mask++){
        unsigned dense[CLASSES],n=0;
        for(unsigned c=0;c<CLASSES;c++)if(mask&(1u<<c))dense[n++]=c;
        for(unsigned c=0;c<=CLASSES;c++){
            unsigned expected=CLASSES;
            for(unsigned k=0;k<n;k++)if(dense[k]==c)expected=k;
            assert(rank_head(mask,c)==expected);heads++;
        }
        for(unsigned k=0;k<n;k++){
            unsigned bytes=56u+8u*dense[k];
            assert(bytes>=56u&&bytes<=184u&&bytes%8u==0);
            layouts++;
        }
        masks++;
    }
    for(unsigned a=0;a<CLASSES;a++)for(unsigned b=0;b<CLASSES;b++){
        unsigned max=a>b?a:b,old=2u*(56u+8u*max),exact=112u+8u*(a+b);
        assert(exact<=old&&old-exact==8u*(max-(a<b?a:b)));
        saved+=old-exact;pairs++;
    }
    printf("PASS masks=%llu heads=%llu layouts=%llu pairs=%llu saved=%llu\n",(unsigned long long)masks,(unsigned long long)heads,(unsigned long long)layouts,(unsigned long long)pairs,(unsigned long long)saved);
}
